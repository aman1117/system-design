# Design a Notification System

> **Asked at:** Meta, Google, Amazon, Microsoft, Uber, Netflix, LinkedIn, Airbnb, Stripe, DoorDash and any company with mobile apps · **Difficulty:** ★★☆ (★★★ with campaigns, multi-tenancy and cost) · **Time:** 45–60 min
> **Concepts:** [`messaging`](../messaging/), [`reliability`](../reliability/), [`api_design`](../api_design/), [`databases`](../databases/), [`caching`](../caching/), [`networking`](../networking/), [`estimation`](../estimation/), [`observability`](../observability/)
> **Prerequisite reading:** queues, DLQs, the outbox and "exactly-once = at-least-once + idempotency" in [`messaging`](../messaging/) ([`messaging/work_queue.hpp`](../messaging/work_queue.hpp), [`messaging/outbox.hpp`](../messaging/outbox.hpp)); backoff with jitter, retry budgets, circuit breakers, bulkheads and rate limiters in [`reliability`](../reliability/); webhook signatures in [`api_design/webhooks.hpp`](../api_design/webhooks.hpp). Producers of notifications: [`05-news-feed.md`](05-news-feed.md), [`06-chat-system.md`](06-chat-system.md).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A notification system looks like "put a message on a queue and call APNs". The real problems are
elsewhere: **isolation** (a 200 M-user marketing blast must not delay a login code), **choosing
between duplicates and losses per category** at a provider boundary that offers no transactions,
**time** (quiet hours, time zones, notifications that expire), **policy** (preferences, opt-outs,
frequency caps that no product team may bypass) and **cost** (SMS and email, not servers, are the
bill).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: channels, who sends (internal teams? campaigns?), categories (security vs social vs marketing), latency per category, preferences and compliance | You separate transactional from bulk traffic before drawing anything |
| 5–10 | Estimates: notifications/s by channel, campaign burst, provider throughput, storage, **cost per channel** | You notice SMS/email dominate cost and campaigns dominate bursts |
| 10–15 | API (send, batch, campaign, preferences, devices, inbox) and data model | Idempotency keys, TTL/expiry, collapse keys, categories |
| 15–25 | High-level design: intake → priority topics → orchestrator (policy) → channel queues → senders → providers → feedback | Policy in one place; channels isolated; feedback loop for invalid tokens and bounces |
| 25–40 | Deep dives: delivery semantics and dedup; priority isolation and backpressure; provider integration; scheduling and time zones | Arithmetic for the isolation argument; per-category loss/duplicate choice |
| 40–45 | Failures, observability (delivery funnel), cost, platform/governance | Staleness, insurmountable backlogs, SMS fraud, team quotas |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Which channels: mobile push, in-app inbox, email, SMS, web push, WhatsApp? | Each has different providers, costs, payload limits and failure modes |
| Who calls us: one product, or a platform for dozens of internal teams? | A platform needs quotas, template ownership and centrally enforced policy |
| Categories and their latency: security codes, transactional (order shipped), social (someone replied), marketing? | Seconds for a login code; minutes are fine for a digest; marketing is throttled on purpose |
| Bulk campaigns? To how many users, how fast? | 10^8-recipient bursts are the capacity and isolation problem |
| Must notifications respect local time, quiet hours, frequency caps? | Requires per-user scheduling and state |
| Delivery and open tracking? | Requires a feedback pipeline and an analytics store |

**Functional requirements**

1. Internal services send a notification to a user (or a list) with a category, template and
   data; the system picks channels and devices per the user's preferences.
2. Bulk campaigns to a segment, optionally at a local time, at a controlled rate.
3. Users manage preferences per category × channel, quiet hours and unsubscribe (one click for
   email, `STOP` for SMS).
4. An in-app inbox (bell icon) with unread counts, real-time when the app is open.
5. Scheduling (send at), expiry (do not deliver after), aggregation ("Ana and 12 others liked
   your photo"), deduplication.
6. Delivery tracking: accepted → sent to provider → delivered/bounced → opened, per channel.

**Non-functional requirements**

| Property | Target | Reasoning |
|---|---|---|
| Latency to provider hand-off | Critical (OTP, security): p99 < 2 s (99 of 100 are faster); transactional/social: p99 < 10 s; marketing: best effort within the campaign window | User is waiting for a code; social can tolerate seconds |
| Intake availability | 99.99% | Producers must be able to enqueue even if channels are degraded |
| Durability | An accepted (202) request is never silently dropped; it ends in sent, suppressed, expired or failed | Auditable outcomes |
| Duplicates | Rare, and chosen per category (duplicate OTP OK; duplicate marketing SMS not) | Provider boundary prevents exactly-once |
| Compliance | Never send to an opted-out address; honour quiet hours; keep consent records | Legal (CAN-SPAM, TCPA, GDPR) and trust |
| Throughput | 300 k notifications/s peak sustained, campaigns of 200 M recipients within 30–60 min | From section 2 |

**Out of scope:** deciding *what* to notify about (ranking candidate notifications, though we
leave a hook), the in-app real-time transport itself (reuse the gateway tier from
[`06-chat-system.md`](06-chat-system.md)), building an email MTA from scratch.

## 2. Back-of-the-envelope estimates

Assumptions: **1 B registered users, 500 M DAU**, **10 notification requests per DAU per day**
across categories, peak = **3x** average for organic traffic, plus campaigns; **1.5 push devices**
per user; channel mix after preferences: 70% push, 10% email, 0.2% SMS (mostly OTP), and 60%
also written to the in-app inbox.

**Organic intake** (a day has 86,400 s)

```math
\frac{500\text{M} \times 10}{86{,}400} = \frac{5\times 10^{9}}{86{,}400} \approx 57.9\text{k/s avg};\quad \times 3 \approx 174\text{k/s peak}
```

**Campaign burst:** 200 M recipients in 30 min:

```math
\frac{2\times 10^{8}}{1{,}800\ \text{s}} \approx 111\text{k/s}
```

Organic peak + one campaign ≈ **285 k/s**; design for **300 k/s** at the orchestrator.

**Per channel (daily)**

| Channel | Arithmetic | Per day | Avg/s | Peak/s (x3) |
|---|---|---|---|---|
| Push sends | 5 B × 70% × 1.5 devices | 5.25 B | 60.8 k | 182 k |
| In-app inbox writes | 5 B × 60% | 3 B | 34.7 k | 104 k |
| Email | 5 B × 10% | 500 M | 5.8 k | 17.4 k |
| SMS | 5 B × 0.2% | 10 M | 116 | 350 |

**Provider connections (Little's law, from [`estimation`](../estimation/)).** Throughput = requests
in flight ÷ latency. At 182 k push/s and ~100 ms per APNs/FCM request, you need 182 k × 0.1 s =
**18.2 k requests in flight** (one slot, busy 0.1 s per request, finishes 10 per second). HTTP/2
multiplexes many streams per connection; at an assumed ~500 concurrent streams per connection that
is ~37 connections, ~80 with 2x headroom, spread over ~20 sender workers. (Measure the
per-connection stream limit the provider advertises.)

**SMS throughput is provider-limited:** US carriers rate-limit per sending number (on the order
of 1 msg/s for a standard long code, ~100/s for a short code, per provider documentation; check
current limits). 350 SMS/s at peak needs a few short codes or a pool of numbers per provider.

**Storage**

| Item | Arithmetic | Result |
|---|---|---|
| Notification + attempt log | 5 B/day × 500 B = 2.5 TB/day; 30 days hot × 3 replicas | 225 TB hot; 90 days archived in object storage (225 TB once) |
| In-app inbox | 1 B users × last 200 × 300 B | 60 TB (× 3 = 180 TB) |
| Preferences | 1 B × ~1 KB | 1 TB; hot half (DAU) cached: ~500 GB |
| Device tokens | 1.5 B × ~300 B | 450 GB |
| Dedupe keys, 24 h | 5 B × ~64 B | 320 GB in Redis (or a 1 h window, even at the 300 k/s peak: ~70 GB) |

**Policy lookups:** every notification reads preferences, suppression, frequency counters and
device list: ~4 lookups × 300 k/s = **1.2 M cache reads/s**, so policy data must be cached
(look-aside with invalidation on change, [`caching`](../caching/)).

**So what.** (1) The system is **write-light and policy-heavy**: 300 k/s of orchestration, each
needing ~4 cached lookups. (2) **Campaigns are 40% of peak** and must be isolated from critical
traffic. (3) Push needs only tens of HTTP/2 connections; SMS is **throughput-limited by carriers**
and email by sender reputation, not by your servers. (4) Section 11 shows SMS and email dominate
cost by an order of magnitude, so channel choice is the cost lever.

## 3. API design

**Send (internal producers, gRPC or REST):**

```http
POST /v1/notifications
Authorization: Bearer <service token for producer "social-comments">
Idempotency-Key: comment-reply:8812:42
```

```json
{
  "recipient": { "user_id": "42" },
  "type": "comment_reply",
  "category": "social",
  "priority": "high",
  "template": { "id": "comment_reply", "version": 7 },
  "data": { "actor_id": "77", "actor_name": "Ana", "post_id": "1790012345678901248", "snippet": "Totally agree" },
  "collapse_key": "post:1790012345678901248:replies",
  "aggregation": { "key": "replies:1790012345678901248", "window_s": 300 },
  "expires_at": "2026-11-19T12:00:00Z",
  "channels": null
}
```

```json
202 Accepted
{ "notification_id": "ntf_01JD3S8Q6V8X", "status": "accepted" }
```

- **Idempotency-Key** is required. A natural key ("comment-reply:{comment_id}:{recipient}")
  makes producer retries and producer-side duplicate events collapse to one notification
  ([`api_design/idempotency.hpp`](../api_design/idempotency.hpp): replay on retry, 422 on
  a different body with the same key).
- `channels: null` means "let the policy engine choose"; producers may only *restrict*
  channels, never override opt-outs.
- `expires_at` is mandatory for time-sensitive categories (an OTP expires in 5 min; a "game
  starts now" push is harmful an hour later).

**Batch and campaigns:**

```json
POST /v1/campaigns
{ "segment_id": "seg_lapsed_30d", "template": { "id": "winback_nov", "version": 2 },
  "category": "marketing", "channels": ["push", "email"],
  "schedule": { "local_time": "10:00", "window_minutes": 60, "respect_quiet_hours": true },
  "max_rate_per_s": 50000, "dry_run": false }
→ 202 { "campaign_id": "cmp_9", "estimated_recipients": 183400000, "status": "scheduled" }
```

`POST /v1/notifications:batch` accepts up to 1,000 recipients with one template for mid-size
fan-outs (e.g. "your group event changed").

**User-facing:**

- `GET /v1/me/inbox?cursor=...&limit=30` (keyset on `(created_at, id)`), `POST /v1/me/inbox/read {"up_to": "ntf_..."}`.
- `GET|PUT /v1/me/notification-settings` with ETag/If-Match ([`api_design/etag.hpp`](../api_design/etag.hpp)) so two devices don't overwrite each other's changes:

```json
{ "timezone": "Asia/Kolkata", "quiet_hours": { "start": "22:30", "end": "07:30" },
  "categories": { "social": { "push": true, "email": false }, "marketing": { "push": false, "email": true } } }
```

- `POST /v1/me/devices {"platform":"ios","token":"...","app_id":"com.example","locale":"en-IN"}`
  upserts by token (tokens rotate; the same token re-registered must not create a second device).
- Email one-click unsubscribe: `List-Unsubscribe` and `List-Unsubscribe-Post` headers pointing
  to a signed URL `POST /u/{token}`; SMS `STOP` arrives via the provider's inbound webhook.

**Provider callbacks:** `POST /v1/providers/{name}/events` (bounces, complaints, delivery
receipts, inbound STOP), verified by the provider's signature scheme (HMAC with timestamp, as in
[`api_design/webhooks.hpp`](../api_design/webhooks.hpp)) and processed idempotently by event id.

**Limits:** per-producer quotas (token bucket per team and category), 429 with `Retry-After`;
`400 TEMPLATE_DATA_INVALID` at intake (validate against the template's schema before
accepting, so failures surface to the producer, not in a DLQ hours later).

## 4. Data model and storage choice

| Table / key | Store | Key | Contents |
|---|---|---|---|
| `intake` | Sharded SQL, 32 shards by `hash(producer, idempotency_key)` | `(producer, idempotency_key)` unique | three tables per shard written in one local transaction: `idempotency`, `request` (body, notification_id), `outbox`; hourly partitions dropped after 24 h |
| `notifications` | Wide-column (Cassandra), written by consumers from Kafka | `notification_id` | request, resolved channels, final status per channel, TTL 30 d |
| `attempts` | Wide-column | `(notification_id)`, `(channel, device_id, attempt)` | provider, provider message id, status, error, timestamps |
| `idempotency` | Intake SQL shard (authority) + Redis `SET NX` filter | `(producer, key)` | notification_id, request fingerprint, TTL 24 h |
| `inbox` | Wide-column | `(user_id)`, `created_at DESC, id` | rendered title/body, deep link, read flag, aggregation count |
| `preferences` | SQL (source of truth) + cache | `user_id` | per category × channel switches, quiet hours, timezone, locale, version |
| `devices` | SQL/wide-column | `(user_id, device_id)`; secondary `token → device` | platform, app id, token, last_seen, status (active, invalid) |
| `suppression` | KV + bloom filter in memory | `(channel, sha256(address))` | reason (hard bounce, complaint, unsubscribed, STOP), timestamp |
| `freq` | Redis | `fc:{user}:{category}:{window}` | sliding-window counter |
| `aggregation` | Redis | `agg:{user}:{key}` | actor list, count, first-seen, flush time |
| `schedule` | Wide-column | `((due_minute, shard))`, `notification_id` | delayed sends, partitioned by minute |
| `templates` | SQL | `(template_id, version, locale, channel)` | immutable versions, schema of `data` |

**Why these choices.** The notification and attempt logs are append-heavy (~300 k/s), queried
by id or by user, and expire: a wide-column LSM store with TTLs fits (no cross-row
transactions needed). Preferences and templates are small, relational, change rarely and need
strong consistency on write (an unsubscribe must stick): a SQL database, read through a cache
invalidated on change (CDC → delete, [`caching`](../caching/)). Suppression lists are checked on
every send: an in-memory bloom filter answers "definitely not suppressed" for most addresses
without a lookup ([`probabilistic`](../probabilistic/)): adding an address sets its bits, so one unset
bit proves it was never added, while set bits may come from others. Positives are confirmed in the KV
store.

**The intake transaction, committed and sized.** "Unique key + request row + outbox row in one
transaction" needs a store with local multi-row transactions, which Cassandra is not, at 300 k/s.
Use **sharded SQL keyed by `hash(producer, idempotency_key)`**: the uniqueness check, the request
row and the outbox row all live on the shard that owns the key, so every intake is a single-shard
transaction and each shard runs its **own outbox relay** to Kafka (re-keyed by `user_id` there;
order across producers for one user is not needed, aggregation uses timestamps). Sizing, with a
labelled assumption of ~10 k such three-insert transactions/s per primary at target utilization
(group commit on NVMe; benchmark yours): $300\text{k} / 10\text{k} = 30$ → **32 shards** (a power
of two to split later), primary + 2 replicas = 96 nodes. A commit waits for one
**semi-synchronous replica's ack** before the API returns 202; with asynchronous replication a
primary loss would drop requests that were already acknowledged. The ~10 k/s per primary assumption
includes that extra **cross-AZ** round trip (~0.5–1 ms), which group commit amortizes across a
batch: the 2 replicas sit in the 2 other AZs, so the acking replica is never in the primary's AZ
and an AZ loss cannot take an acknowledged request with it. Set the semi-sync timeout very high
(MySQL's `rpl_semi_sync_source_timeout` defaults to 10 s, after which it silently degrades to
async) or alert on the fallback, because a silent fallback re-opens the loss window. Storage is short-lived: ~5 B
requests/day × ~800 B for the three rows ≈ 4 TB/day, ~125 GB per shard, dropped by hourly
partition after the 24 h idempotency window (the 30-day log lives in Cassandra). A 10-minute Kafka
outage parks $300\text{k} \times 600 \approx 180$ M outbox rows (~110 GB, ~3.4 GB per shard),
which the relays drain in minutes. Campaigns can skip this path (their key
`(campaign_id, user_id)` is deterministic, so the campaign service publishes its checkpointed
expansion straight to the bulk topic and the orchestrator's dedupe catches replays), cutting
intake to the ~174 k/s organic peak and ~20 shards. The alternative, **Kafka-first with a
Cassandra LWT** (`INSERT ... IF NOT EXISTS` on the key, a Paxos round of ~4 round trips, then
produce), avoids SQL but leaves a crash window between claim and produce, so the key record needs
a `published` flag that a retry with the same key checks and repairs.

**Access patterns**

| Access pattern | Rate (peak) | Served by |
|---|---|---|
| Intake + idempotency check | 300 k/s | One single-shard transaction on the intake SQL shard owning `(producer, key)`: unique key + request row + outbox row (the authority); Redis `SET NX` in front as a fast duplicate filter |
| Policy lookups (prefs, suppression, caps, devices) | ~1.2 M/s | caches; DB on miss |
| Write attempt status | ~250 k/s | `attempts` |
| Inbox read | ~50 k/s | `inbox` by `user_id` |
| Scheduler scan | 1 query per (minute, shard) | `schedule` partition |
| Token invalidation | ~1–5 k/s | `devices` via `token → device` |

## 5. High-level design

```mermaid
flowchart LR
    P["Producers<br/>product services"] --> API["Notification API<br/>auth, quotas, idempotency"]
    CMP["Campaign service<br/>segment expansion"] --> API
    API --> DB[("Intake SQL shards<br/>key, request, outbox")]
    DB -->|"outbox relay per shard"| K1["Kafka by priority<br/>critical, high, normal, bulk"]
    SCH["Scheduler<br/>minute buckets"] --> K1
    K1 --> ORC["Orchestrator<br/>policy engine"]
    ORC --> POL[("Prefs, suppression,<br/>caps, devices: cached")]
    ORC -->|"defer: quiet hours, send_at"| SCH
    ORC --> QP["Push queue"]
    ORC --> QE["Email queue"]
    ORC --> QS["SMS queue"]
    ORC --> QI["In-app queue"]
    QP --> SP["Push senders<br/>HTTP/2 pools"]
    QE --> SE["Email senders"]
    QS --> SS["SMS senders<br/>multi-provider"]
    QI --> INB[("Inbox store")]
    INB --> RT["Real-time gateway<br/>if app open"]
    SP --> APNS["APNs / FCM"]
    SE --> ESP["Email provider / MTA"]
    SS --> SMSP["SMS providers A, B"]
    APNS --> FB["Feedback ingest<br/>receipts, bounces, invalid tokens"]
    ESP --> FB
    SMSP --> FB
    FB --> POL
    FB --> AN[("Analytics / funnel")]
```

**Components.**

- **Notification API**: authenticates the producer, enforces its quota, validates template data,
  checks the idempotency key, writes key, request and outbox row in one single-shard transaction
  (section 4) and returns 202. Intake depends on
  nothing else, so producers can enqueue even when channels or providers are down.
- **Kafka topics per priority** (critical, high, normal, bulk), partitioned by `user_id` so one
  user's notifications are processed in order (needed for aggregation and frequency caps).
- **Orchestrator** (the policy engine; stateless workers per priority): drop if expired; resolve
  preferences, suppression and quiet hours; apply frequency caps and aggregation; dedupe;
  choose channels and devices; render the template per locale; enqueue per channel.
- **Channel senders**: one pool per channel and provider, each with its own rate limiter,
  circuit breaker and retry policy (bulkheads, [`reliability`](../reliability/)).
- **Feedback ingest**: provider responses and webhooks update attempt status, remove invalid
  tokens, add hard bounces and complaints to suppression, and feed the delivery funnel.

**Critical path: a social push, including an invalid token.**

```mermaid
sequenceDiagram
    participant PR as Producer
    participant API as Notification API
    participant DB as Intake SQL shard
    participant R as Outbox relay
    participant K as Kafka high
    participant L as Log writers
    participant O as Orchestrator
    participant C as Policy caches
    participant Q as Push queue
    participant S as Push sender
    participant AP as APNs
    participant F as Feedback ingest
    PR->>API: POST notification, Idempotency-Key
    API->>DB: one single-shard txn: key, request row, outbox row
    DB-->>API: committed, semi-sync replica acked
    API-->>PR: 202 ntf_01JD
    R->>DB: poll this shard's outbox
    R->>K: event keyed by user_id, then mark outbox row sent
    K->>L: consume
    L->>L: write 30-day log row in Cassandra
    K->>O: consume
    O->>C: prefs, suppression, freq cap, devices of user 42
    C-->>O: push on, 2 iOS devices, cap ok, not quiet hours
    O->>O: check expiry, aggregate window, dedupe key, render en-IN
    O->>Q: 2 push jobs, collapse id post replies
    Q->>S: job device d1
    S->>AP: HTTP/2 POST, apns-collapse-id, apns-expiration
    AP-->>S: 200 accepted
    Q->>S: job device d2
    S->>AP: HTTP/2 POST
    AP-->>S: 410 Unregistered
    S->>F: token of d2 invalid
    F->>C: mark device d2 invalid, stop sending to it
    S->>Q: ack both jobs, record attempt status
```

**Critical path: an OTP over SMS with provider failover.**

```mermaid
sequenceDiagram
    participant AU as Auth service
    participant API as Notification API
    participant O as Orchestrator critical lane
    participant SS as SMS sender
    participant A as SMS provider A
    participant B as SMS provider B
    AU->>API: POST category security, expires in 5 min
    API->>O: critical topic, no batching
    O->>SS: send OTP, attempt 1
    SS->>A: send, hedge timer 300 ms, hard timeout 2 s
    Note over SS,A: no accept within 300 ms, about 5 percent of sends
    SS->>B: hedged send, same code, same reference id
    B-->>SS: accepted after 400 ms
    SS-->>O: sent via B, about 0.7 s after accept
    A-->>SS: accepted late
    SS->>SS: breaker for A records slow call
    Note over SS,B: both deliver, so the user gets the same code twice, acceptable for OTP
```

## 6. Deep dives

### 6.1 Delivery semantics: duplicates vs losses, decided per category

**The problem.** Every stage (intake, Kafka, orchestrator, channel queue, sender) can crash after
doing work and before recording it. Inside your system you get exactly-once *effects* with
at-least-once delivery and idempotent stages ([`messaging`](../messaging/)). At the provider
boundary you can't: APNs, FCM, SMS and email providers accept a request and give you no
transaction to commit atomically with your own state. A sender that crashes after the provider
accepted but before recording "sent" will, on retry, send again.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| At-most-once | Mark sent *before* calling the provider; never retry after a crash | Never a duplicate | Crashes and timeouts lose notifications | Marketing SMS/email where a duplicate costs money and trust |
| At-least-once | Record *after* provider accepts; retry on crash/timeout | Never silently lost | Duplicates in the crash/timeout window | OTP, security alerts, transactional |
| At-least-once + device-side collapse | At-least-once, plus a stable `apns-collapse-id` / FCM `collapse_key` per notification | A duplicate push replaces the first on the device; looks like exactly-once to the user | Push only; collapses also merge distinct notifications sharing the key | All push |
| At-least-once + provider idempotency | Send a client reference the provider dedupes on, or query status by reference before retrying | Near exactly-once | Not universally supported; extra calls | Providers that support it |

**Choice: per category.** Critical and transactional: at-least-once (a second login code is
harmless; a missing one locks the user out). Push: at-least-once with collapse ids. Marketing
SMS and email: at-most-once at the provider boundary (record "attempting" first, never retry an
attempt whose outcome is unknown). The **internal** dedupe key is
`(notification_id, channel, device_or_address)` in Redis with a 24 h TTL: a replayed Kafka event
or a redelivered queue job ([`messaging/work_queue.hpp`](../messaging/work_queue.hpp) visibility
timeouts) finds the key and skips. Producer-level duplicates are already removed by the
idempotency key at intake.

**How big is the window?** If a sender crashes once per ~10^7 sends and provider timeouts with
unknown outcome occur on ~0.1% of requests, at-least-once produces **up to** ~0.1% duplicates
(a timed-out request that the provider did deliver, then retried). That number, not the crash
rate, is what to quote and to monitor (duplicate rate per channel from device-side or open
telemetry).

### 6.2 Isolation, priority and backpressure: the campaign must not delay the login code

**The arithmetic.** If a 200 M-recipient campaign shares a FIFO queue with everything else and
the orchestrator drains 300 k/s, an OTP enqueued behind it waits

```math
\frac{2\times 10^{8}}{3\times 10^{5}\ \text{/s}} \approx 667\ \text{s} \approx 11\ \text{minutes}
```

and expires unread. Isolation is a requirement, not an optimization.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| One shared queue | FIFO for everything | Simple | Head-of-line blocking by bulk traffic | Never at scale |
| Priority field in one queue | Consumers pick higher priority first | One queue | Logs (Kafka) can't reorder; starvation of low priority | Queues with native priority (small scale) |
| **Separate topics + separate worker pools per priority** | critical / high / normal / bulk lanes, each with its own consumers and capacity | Hard isolation (bulkheads); per-lane SLOs; bulk can be paused | More topics and pools to run | Default |
| Weighted fair queueing per producer/tenant | Deficit round robin across tenants inside a lane: each round a tenant may spend its weight in credits, unused credits carry over | One team can't starve another | Scheduler complexity | Platforms with many internal teams |

**Choice:** four lanes with **reserved** capacity for critical (it never shares workers or
provider connections with bulk), per-producer quotas inside each lane, and a **campaign
throttle** (`max_rate_per_s`) enforced by the campaign service with a token bucket
([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)). Per-provider rate limiters
sit in the senders because providers throttle you (HTTP 429/503 from push services, carrier
limits for SMS).

**Backpressure and staleness.** When a provider degrades, its channel queue grows. Two rules from
the AWS Builders' Library guidance on insurmountable backlogs: (1) **expire** items whose
`expires_at` has passed instead of delivering stale notifications (a "your driver is arriving"
push 40 minutes late is worse than none; Netflix's RENO applies a staleness filter for the same
reason); (2) when recovering, drain **newest first** for social categories (LIFO), because the
newest items are the ones still worth sending, and let low-priority lanes shed. Monitor queue
age, not just depth.

### 6.3 Provider integration: push, email and SMS each fail differently

| Concern | Push (APNs, FCM) | Email | SMS |
|---|---|---|---|
| Protocol | HTTP/2 with token (JWT) or certificate auth (APNs); HTTP v1 API with OAuth (FCM) | SMTP or provider API | Provider REST API |
| Payload | ~4 KB max | Large, HTML + text | 160 GSM-7 chars per segment (70 UCS-2); longer = multiple billed segments |
| Invalid address signal | APNs 410 `Unregistered`; FCM `UNREGISTERED` | Hard bounce, complaint (feedback loop) | Carrier error codes, inbound `STOP` |
| Offline handling | APNs keeps only the latest notification per app for an offline device; FCM stores up to 100 non-collapsible messages per device, then discards them and tells the app to sync | Recipient's mail server queues | Carrier retries for a limited time |
| Throughput limit | Your connection count and provider throttling | Sender reputation, receiver throttling | Carrier limits per sending number |
| Cost | No per-message fee | ~\$0.10 per 1,000 (SES list price) | ~\$0.008 per US segment at list price (varies by country, often far higher) |

**Mechanics you should name:**

- **Connection pools.** Keep long-lived HTTP/2 connections to APNs/FCM (handshakes are expensive,
  [`networking`](../networking/)); size by Little's law (section 2); spread across sender hosts.
- **Retries** with capped exponential backoff and **full jitter** (before retry $k$ wait a random
  time between 0 and $\text{base} \cdot 2^k$, at most a fixed cap), under a **retry budget** (e.g.
  retries ≤ 10% of requests): a provider brown-out then costs at most 1.1x the load, not the 3x of
  three attempts each ([`reliability/resilience.hpp`](../reliability/resilience.hpp) measures retry
  amplification). Retry only retryable errors (429, 5xx, timeouts); never retry 400/410.
- **Circuit breaker per provider**, with **failover** for SMS (provider A → B; keep both warm with
  a small share of traffic, or failover will hit cold rate limits).
- **Hedging, not timeout-then-failover, for the critical lane.** A 2 s timeout followed by a retry
  on B cannot meet a 2 s p99: every slow call already spent the budget. Instead send to A and, if A
  has not accepted within ~300 ms (assumed to be A's p95 accept latency), send the same code to B as
  well and take the first acceptance ([`reliability`](../reliability/) hedging). Only ~5% of sends
  are hedged, so the slowest 1% of all sends is the slowest fifth of those: p99 ≈ 300 ms + B's
  80th-percentile accept latency, well under 1.5 s, unless both are slow. The price is duplicates:
  ~5% of OTPs are hedged and A usually delivers its copy too, so **~5% of users get the same code
  twice** (harmless, because the auth service generated one code), and SMS spend on OTPs rises ~5%
  (\~\$120 k/month at section 11's volume; hedging later, at A's p98, cuts both to ~2% but adds that
  later hedge delay to every hedged send). Track the hedge rate and the duplicate-OTP rate as SLIs;
  once A's breaker opens, sends go straight to B and the hedge rate returns to zero.
- **Token hygiene.** Invalid tokens are a large fraction of a mature app's device table; deleting
  them on 410/UNREGISTERED keeps push sends (and their latency) proportional to real devices.
  Also expire devices not seen for ~60–90 days.
- **Email reputation.** SPF, DKIM and DMARC; warm up new sending IPs; separate IPs/domains for
  transactional and marketing mail so a marketing complaint spike can't land password resets in
  spam; honour one-click unsubscribe (major mailbox providers have required it of bulk senders
  since 2024) and suppress hard bounces and complainers immediately.

### 6.4 Scheduling, time zones and quiet hours

**The problem.** "Send at 10:00 local time" for 183 M users across ~40 UTC offsets; "deliver after
quiet hours end"; "remind me in 3 days". You need a durable timer for hundreds of millions of
items with minute precision.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Poll the DB | `SELECT ... WHERE send_at <= now()` every few seconds | Simple | Index hot spot on time; scans get expensive; double-firing without locks | Small scale |
| Broker delay feature | Enqueue with a delay (SQS allows at most 15 minutes) | Managed | Max delay too short for days; no cancellation | Short retries/backoff |
| In-memory timer wheel per node | Hashed timing wheel with persisted items | Very cheap per timer | Rebuild on restart; ownership on failover | Short horizons |
| **Minute-bucketed time index** | Write to partition `(due_minute, shard)`; per shard, a leased scanner reads the bucket when the minute arrives and publishes to Kafka | Bounded partitions, horizontal, cancellable (delete row), at-least-once with dedupe | Minute granularity; lease/fencing needed | Default for long horizons |

**Choice:** minute buckets with 256 shards per minute. A scanner owns a shard via a lease with a
fencing token ([`consensus`](../consensus/)), so after a failover a zombie scanner can't
double-publish without the dedupe key catching it.

**Spreading the campaign.** Computing each user's `due_minute = 10:00 local + hash(user_id) mod 60
minutes` turns a 183 M-user campaign into per-time-zone waves (the remainder is 0 to 59, and a good
hash makes each equally likely, so 1/60 of the users per minute). The largest single offset might
hold ~30% of recipients: 55 M over 60 minutes = **15 k/s**. If all of them were due in the single
minute 10:00, that would be 55 M / 60 s = 917 k/s, three times the whole 300 k/s pipeline. Time zones
plus jitter are free load levelling.

**Quiet hours** are evaluated by the orchestrator at send time (preferences can change after
scheduling). The interval crosses midnight, so the test is "after 22:30 *or* before 07:30": a
non-critical notification arriving at 23:10 with quiet hours 22:30–07:30 is re-scheduled to 07:30 +
jitter, unless it will have expired by then (then drop and record `expired`). Critical categories
bypass quiet hours by policy, and that policy lives in one place.

### 6.5 Policy: preferences, frequency caps and aggregation

The orchestrator applies an ordered pipeline, cheapest and most decisive checks first:

1. **Expired?** Drop.
2. **Suppressed / unsubscribed / category off?** Drop (bloom filter first).
3. **Quiet hours?** Defer.
4. **Aggregation:** if an aggregation key is open (e.g. `replies:{post}` within 5 min), add the
   actor and stop; a timer flushes "Ana and 12 others replied" once.
5. **Frequency cap:** sliding-window counter per user × category (e.g. ≤ 3 social pushes/hour, ≤ 1
   marketing push/day; `SlidingWindowCounter` in
   [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)); over the cap → in-app only
   or digest.
6. **Channel selection and device fan-out.**
7. **Render** (template version pinned at intake, locale fallback chain `en-IN → en → default`).

Aggregation and caps need per-user state and order, which is why topics are keyed by
`user_id`: one consumer owns a user's partition, so counters and aggregation windows have a
single writer. LinkedIn's Air Traffic Controller describes the same idea at product level:
decide centrally the right channel, time and frequency per member instead of letting each
product team notify independently.

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x organic (1.7 M/s peak) | Policy lookups 17 M/s; Redis counters | Co-locate policy state with the user partition (local caches per orchestrator partition, since partitions are keyed by user) |
| 10x campaigns | Provider throttling, email reputation | Longer campaign windows, per-provider pacing, more sending IPs warmed gradually |
| Many internal teams | Noisy neighbours, template sprawl | Per-team quotas and lanes, template review, per-team cost attribution |
| Global | Data residency, provider regions, latency | Regional deployments with users homed by region; preferences replicated; APNs/FCM are global, SMS providers chosen per country |

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| APNs/FCM brown-out (429/5xx) | Error rate and latency per provider | Backoff + jitter under a retry budget, breaker; expire stale items; lanes isolate critical | Social pushes delayed or dropped after expiry |
| SMS provider outage | Hedge rate jumps, breaker opens | Hedges cover the first seconds; then fail over to provider B (kept warm) | OTPs ~0.5 s slower, a burst of duplicate codes |
| Orchestrator crash | Consumer lag, group rebalance | Kafka redelivers; dedupe keys prevent duplicate sends | Seconds of delay |
| Campaign floods the system | Bulk lane lag | Bulk has its own pool and throttle; pause campaign | None for other categories |
| Policy cache down | Error rate | Fail **closed** for marketing (don't send without preferences), fail open only for critical/security | Marketing delayed |
| Scheduler shard owner dies | Lease expiry | New owner with fencing token; catch up from the bucket | Scheduled sends late by the lease timeout |
| Poison notification (bad template data) | Repeated render failure | Validate at intake; retry topic then DLQ with alert ([`messaging`](../messaging/)) | That one notification |
| Backlog after an outage | Queue age | Drop expired, LIFO for social, shed bulk; never drain hours-old OTPs | Some notifications intentionally skipped |
| Mass invalid tokens after app re-install wave | 410 rate | Automatic token cleanup | None |

## 9. Security, privacy and abuse

- **Policy cannot be bypassed.** Producers send intents, not raw provider calls; only the
  platform holds provider credentials (stored in a secrets manager, rotated). This is what makes
  opt-outs, quiet hours and caps enforceable.
- **PII minimization.** Push payloads and SMS bodies are visible on lock screens and to carriers:
  no sensitive content (balances, health) in them; deep-link to the app instead. Encrypt
  templates' rendered output at rest; expire logs (30 days hot).
- **Consent records.** Store when and how consent was given and withdrawn (TCPA, GDPR); honour
  `STOP`/unsubscribe within seconds via the feedback pipeline.
- **SMS pumping fraud.** Attackers trigger OTPs to premium-rate numbers to earn a share of the
  fees. Rate-limit OTP per phone number, per IP and per country; block high-risk destination
  ranges; prefer push/app-based codes or passkeys; alert on SMS spend anomalies.
- **Phishing and spoofing.** DMARC enforcement on your domains; signed links; never let
  producer-supplied data inject raw HTML into email templates (escape by default).
- **Producer authentication.** mTLS or service tokens per team; quotas per team.

## 10. Observability and SLOs

**The delivery funnel** is the core dashboard, per channel, category and producer:
`requested → accepted → suppressed / expired / capped → sent to provider → provider accepted →
delivered (where reported) → opened`. Sudden drops between stages localize problems
(e.g. "provider accepted" fine but "delivered" down → device-side or carrier issue).

| SLI | SLO |
|---|---|
| Intake availability | 99.99% of valid requests get 202 |
| Critical lane latency (accept → provider accepted) | p99 < 2 s |
| High lane latency | p99 < 10 s |
| Outcome completeness | 100% of accepted requests reach a terminal state within `expires_at` + 1 h |
| Duplicate rate (push, from collapse telemetry) | < 0.1% |
| OTP hedge rate / duplicate-OTP rate | ~5% / < 6%; alert when the hedge rate doubles (provider A degrading) |

Alerts: multi-window burn rates (errors now ÷ errors the SLO allows) on the critical-lane latency
SLO ([`observability/slo.hpp`](../observability/slo.hpp)), queue **age** per lane, provider error rate
and breaker state, invalid-token rate, bounce and complaint rates (email reputation), SMS spend per
hour (fraud), opt-out rate per campaign (the product health signal).

## 11. Cost

Assumptions, labelled approximate: SMS **~\$0.008 per US segment** (list price order of
magnitude; international routes are often several times higher); email via a managed service
**\$0.10 per 1,000** (Amazon SES list price); push **\$0** per message from APNs/FCM; general
compute **\$500/box-month**; storage node **\$1,500/month** for ~4 TB of data; object storage
**\$0.023/GB-month**.

| Item | Arithmetic | \$/month |
|---|---|---|
| SMS | 10 M/day × 30 × \$0.008 | **2,400,000** |
| Email | 500 M/day × 30 = 15 B × \$0.10/1,000 | **1,500,000** |
| Push | 5.25 B/day × \$0 | 0 |
| Orchestrators, senders, API, scheduler | ~200 boxes × \$500 | 100,000 |
| Kafka | ~20 brokers × \$1,000 | 20,000 |
| Intake SQL shards (key + request + outbox) | 32 shards × 3 nodes × \$1,500 | 144,000 |
| Redis (dedupe, caps, policy caches) | ~1.5 TB RAM × \$10/GB | 15,000 |
| Logs + inbox (hot) | (225 + 180) TB / 4 TB ≈ 100 nodes × \$1,500 | 150,000 |
| Archive | 225 TB × \$23/TB | 5,000 |
| OTP hedging (duplicate SMS, section 6) | ~5% × \$2.4 M | 120,000 |

Total ≈ **\$4.45 M/month, ~90% of it SMS and email**. Levers, in order:
(1) **channel policy**: push or in-app first, email for digests, SMS only for OTP fallback; moving
half the OTPs to push or passkeys saves ~\$1.2 M/month; (2) **SMS fraud controls** (pumping can
multiply SMS spend overnight); (3) **email volume**: digests and frequency caps instead of
per-event emails; at this volume an in-house MTA fleet with dedicated IPs may be cheaper than
per-message pricing (but reputation management becomes your job); (4) compute and storage are
rounding errors; don't optimize them first.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Push, email, SMS via a queue and workers | Categories with per-category latency, preferences, quiet hours, expiry, campaigns | Treats it as a multi-tenant platform: producer quotas, central policy that teams can't bypass, compliance and consent as requirements, user attention as a budget |
| Data & storage | A notifications table | Idempotency keys, attempt log, devices with token cleanup, suppression lists, minute-bucket scheduler | Log retention and PII minimization designed in; per-user ordering (partition by user) chosen because caps and aggregation need a single writer |
| Scaling | More workers | Lanes per priority, Little's-law sizing of provider connections, campaign throttles | Shows the 11-minute head-of-line arithmetic, time-zone + jitter spreading, carrier/reputation limits as the real throughput ceiling |
| Failure handling | Retries | Backoff with jitter, DLQ, breakers, provider failover | Chooses duplicate vs loss per category at the provider boundary; staleness-aware backlog recovery (expire, LIFO, shed) instead of draining |
| Cost / operability | Not discussed | Server counts | Shows SMS + email are ~90% of cost; channel policy and fraud controls as levers; delivery funnel as the core dashboard |
| Evolution | — | Add a channel | Scoring hook for relevance/send-time, per-team cost attribution, regionalization for residency |

**Principal-only insights for this problem**

1. **The cheapest, most reliable notification is the one you don't send.** User attention is a
   budget, and an opt-out or revoked push permission rarely comes back. Frequency caps,
   aggregation and relevance thresholds protect the channel for the notifications that matter;
   say that the platform's success metric includes opt-out rate, not only volume.
2. **Exactly-once stops at your boundary; choose the failure per category.** Inside, idempotent
   stages give exactly-once effects; at APNs, carriers and mail servers you must pick duplicates
   or losses. OTPs choose duplicates, marketing SMS chooses losses, push uses collapse ids to
   make duplicates invisible. Saying this explicitly is the strongest correctness signal.
3. **Time is part of every notification.** Expiry, quiet hours, local-time scheduling and
   staleness-aware recovery are first-class: after an outage you skip what is no longer worth
   sending instead of draining hours of stale pushes into users' lock screens.
4. **The bill is in the channels, not the servers.** Moving OTPs from SMS to push or passkeys,
   and per-event emails to digests, saves more money than any infrastructure optimization, and
   SMS pumping fraud is a security problem with a direct dollar cost.
5. **Governance is architecture.** Many teams want to notify users. If they can call providers
   directly, no preference or cap is enforceable. Owning credentials centrally, with quotas,
   lanes and cost attribution per team, is the design decision that keeps the system trusted
   as the org grows.

## 13. Common mistakes and red flags

- One queue for all traffic: a campaign blocks password resets.
- "Exactly-once delivery to the phone" claims, with no discussion of the provider boundary.
- No `expires_at`: delivering stale "your ride is here" pushes after a backlog.
- Retrying 410/UNREGISTERED and invalid emails forever; never cleaning tokens.
- Checking preferences at scheduling time only (users change them in between).
- Letting producers pick channels and bypass opt-outs or quiet hours.
- Sending at exactly 10:00 local for everyone (self-inflicted burst) without jitter.
- Ignoring SMS/email cost and SMS pumping fraud.
- Putting sensitive data in push or SMS bodies.
- No delivery funnel: you cannot tell "we didn't send" from "the provider didn't deliver".

## 14. Follow-up questions

1. **How do you guarantee an unsubscribe takes effect immediately?**

   <details><summary>Answer</summary>

   The unsubscribe writes to the preferences/suppression source of truth synchronously (strongly
   consistent SQL), then invalidates caches via CDC. The orchestrator checks policy at send time,
   not only at scheduling. For the cache-invalidation race (a stale read refilling the cache),
   use versioned preferences or leases ([`caching/races.hpp`](../caching/races.hpp)); for email,
   the sender re-checks the suppression list right before handing off to the provider.

   </details>

2. **A user has 6 devices, 3 with stale tokens. What do you send?**

   <details><summary>Answer</summary>

   Send to all active devices of the right app and platform (with a collapse id so a dismissed
   notification can be replaced), delete tokens on 410/UNREGISTERED, and expire devices not seen
   in ~60–90 days. Optionally, once one device reports the notification opened, send a silent
   update to the others to clear it (badge sync).

   </details>

3. **How do you implement "Ana and 12 others liked your photo"?**

   <details><summary>Answer</summary>

   An aggregation key `likes:{photo}` per recipient with a window (e.g. send the first like
   immediately, then batch subsequent ones for 30 min). State lives in Redis (actor set, count,
   flush time) owned by the user's partition so there's a single writer; a timer flushes one
   notification with a collapse id so it replaces the earlier one on the device. The in-app inbox
   row is updated in place (count and actors) rather than adding 13 rows.

   </details>

4. **Kafka is down for 10 minutes. What happens to producers?**

   <details><summary>Answer</summary>

   Intake writes the request, its idempotency key and an outbox row in one transaction on the
   intake SQL shard that owns the key (section 4), returns 202, and the relay publishes when Kafka is back
   ([`messaging/outbox.hpp`](../messaging/outbox.hpp)). Producers see no errors. After recovery,
   the orchestrator drops items past `expires_at` instead of sending them late.

   </details>

5. **How do you test a campaign before sending to 200 M users?**

   <details><summary>Answer</summary>

   `dry_run` computes the recipient count after policy (how many suppressed, capped, in quiet
   hours) without sending; render previews per locale; send to an internal seed list; then ramp
   (1% → 10% → 100%) with automatic pause on guardrails: opt-out rate, complaint rate, error
   rate. Campaigns are deploys and get canaries.

   </details>

6. **Critical-lane p99 went from 1 s to 30 s, all other lanes fine. Debug.**

   <details><summary>Answer</summary>

   Since lanes are isolated, look inside the critical path: SMS provider latency/timeouts (breaker
   state, failover happening?), retry storms within the critical lane, a skewed Kafka partition
   (one user or a hot key, e.g. an attacker triggering OTPs for one number), orchestrator consumer
   lag on the critical topic. SMS spend and per-number OTP rates tell you whether it is an attack.

   </details>

7. **How do you know a push was actually delivered?**

   <details><summary>Answer</summary>

   APNs/FCM acceptance means the provider took it, not that the device displayed it. For
   delivery, the app reports receipt (for data messages, or via a notification service
   extension on iOS) to a telemetry endpoint; opens come from the app. Store them as attempt
   events and compute delivery and open rates per platform; treat them as sampled signals, not
   guarantees.

   </details>

8. **How would you prevent one internal team from flooding users?**

   <details><summary>Answer</summary>

   Per-team quotas at intake (token buckets per producer × category), per-user frequency caps
   that apply across teams (the user experiences the total), review for new templates in
   marketing categories, and cost/volume dashboards per team. Weighted fair queueing within a
   lane stops one team's burst from starving others.

   </details>

### Variants to practice

1. **Fraud alerts from a bank must be acknowledged by the user within 2 minutes or escalate from push
   to SMS to a voice call, with an auditable record of every step.**

   <details><summary>What changes</summary>

   Section 6.1 ends a notification at the provider hand-off, but APNs and FCM accept a request
   without proving anyone saw it, so the system needs an end-to-end acknowledgement: the app calls
   back when the alert is displayed or acted on. Each alert becomes a durable state machine with
   timers (sent, then acked, or escalate at 60 s and again at 120 s), which the minute buckets of
   section 6.4 cannot drive: use a durable workflow engine or a timer service with second precision
   and fenced shard ownership ([`architecture`](../architecture/) section 7). Escalation steps must
   be idempotent and cancel themselves when the ack races them, and the audit trail is the workflow
   history itself. The cost line moves too: every unacknowledged push becomes a billed SMS segment,
   so the escalation rate is a metric finance watches.

   </details>

2. **The system is sold as a platform to 10,000 external tenants, each with its own templates, sending
   domains and provider credentials.**

   <details><summary>What changes</summary>

   Per-producer quotas inside four shared lanes (section 6.2) stop being isolation: one tenant's
   poison template, provider throttling on its own credentials, or a complaint spike on its sending
   domain must not stall the others. Use weighted fair queueing across tenants inside each lane and
   shuffle-shard tenants onto worker groups: with 64 groups and 2 per tenant, two tenants share both
   groups with probability 1/2,016 (there are $64 \times 63 / 2 = 2{,}016$ possible pairs,
   [`reliability`](../reliability/) section 14). Kafka keys become `(tenant, user)`, preferences and
   unsubscribes are scoped per tenant, and per-tenant reputation forces dedicated or tiered sending
   IPs. Cost attribution per tenant stops being a dashboard and becomes the billing system.

   </details>

3. **A live-sports app must alert 50 M subscribers within a few seconds of a goal.**

   <details><summary>What changes</summary>

   Section 6.4 spreads campaigns over time zones and jitter on purpose; here the whole audience is
   due at one instant. 50 M users x 1.5 devices is 75 M pushes; even over 10 s that is 7.5 M/s, 41x
   the 182k/s push peak of section 2, and the per-user policy pipeline of section 6.5 would need ~20
   M cache lookups/s. Flip the order: evaluate preferences when a user subscribes to a team (a
   materialized audience per topic), render once per locale instead of per user, and send through
   provider-side fan-out (FCM topic messaging, which Firebase documents as optimized for throughput
   rather than latency) or, for apps in the foreground, over the persistent-connection tier
   ([`networking`](../networking/) section 14). The SLO is then stated per channel, because the
   provider's fan-out latency is not yours to promise.

   </details>

4. **Non-critical notifications become one daily digest per user at 08:00 local time instead of
   individual sends.**

   <details><summary>What changes</summary>

   Aggregation in section 6.5 keeps Redis keys for 5-minute windows; a 24-hour window for 500 M
   users is too much state for RAM and must survive restarts, so pending items go to a durable
   per-user store keyed `(user_id, day)` with a TTL. The send becomes a scheduled batch: the minute
   buckets of section 6.4 fire one digest job per user, and the largest time zone (~30% of users) is
   150 M digests over the jittered 60-minute window, ~42k/s, while the request path only appends.
   Each digest selects and ranks the day's items, so the job reads a day of one user's events
   (fan-in) instead of reacting to each one, the batch-versus-stream trade of
   [`stream_processing`](../stream_processing/) section 1. Critical categories bypass the digest,
   and an unsubscribe between enqueue and 08:00 still wins because policy is evaluated at send time.

   </details>

## 15. Real-world references

- **Apple, APNs.** Apple Developer Documentation, *Sending notification requests to APNs* and
  related pages: HTTP/2 provider API with token-based (JWT) or certificate authentication,
  `apns-collapse-id`, `apns-expiration`, `apns-priority`, and `410 Unregistered` for tokens that
  are no longer valid; APNs keeps only the most recent notification per app for an offline device.
- **Google, FCM.** Firebase documentation, *Non-collapsible and collapsible messages*: up to four
  collapse keys stored per device; on Android, up to 100 non-collapsible messages stored for an
  offline device, after which they are discarded and the app is told to do a full sync; message
  TTL up to four weeks.
- **Netflix, RENO (2022).** Netflix Technology Blog, *Rapid Event Notification System at
  Netflix*, 2022: server-initiated events routed through priority-based queues to priority-based
  processing clusters, a staleness filter that drops events older than a threshold, and delivery
  to devices over persistent connections (Zuul Push) or mobile push.
- **Uber, RAMEN (2020).** Uber Engineering, *Uber's Real-Time Push Platform*, 2020: replacing
  polling with server push; the first generation sharded connections by user with Ringpop and
  Redis and, at peak, pushed over 70,000 messages per second over up to 600,000 concurrent
  streaming connections; the next generation moved to gRPC bidirectional streaming.
- **LinkedIn.** LinkedIn Engineering, *Air Traffic Controller: Member-First Notifications at
  LinkedIn*: a central system deciding channel, timing and frequency per member; and *Concourse:
  Generating Personalized Content Notifications in Near-Real-Time* (2018), which replaced an
  offline pipeline with hours of delay by near-real-time targeting and ML scoring.
- **AWS Builders' Library.** *Avoiding insurmountable queue backlogs* (drop or deprioritize stale
  work, LIFO under backlog, per-tenant fairness) and *Timeouts, retries, and backoff with jitter*;
  both are case studies in [`messaging`](../messaging/) and [`reliability`](../reliability/).
- **Stripe, webhooks.** Stripe documentation, *Webhooks*: signed payloads and retries with
  exponential backoff for up to three days in live mode, the outbound-notification pattern for
  machine recipients ([`api_design`](../api_design/)).
