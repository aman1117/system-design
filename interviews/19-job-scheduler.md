# Design a distributed job scheduler (cron at scale)

> **Asked at:** Google, Amazon, Microsoft, Uber, Airbnb, Stripe, Netflix, Databricks, platform teams · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`consensus`](../consensus/), [`messaging`](../messaging/), [`reliability`](../reliability/), [`partitioning`](../partitioning/), [`databases`](../databases/), [`observability`](../observability/), [`architecture`](../architecture/)
> **Prerequisite reading:** [`consensus`](../consensus/) sections 9 and 13 (leases, fencing), [`messaging`](../messaging/) sections 3, 8 and 12 (visibility timeouts, delivery semantics, outbox), [`reliability`](../reliability/) sections 3, 8 and 14.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

"Run this at 02:00 every day" sounds like a cron table on one machine. At 50 million schedules it
becomes three hard problems: finding what is due without scanning everything, firing each run once
even while machines pause and fail, and surviving 15 million `0 * * * *` jobs becoming due in the
same second. Your modules hold the mechanisms: leases and fencing in
[`consensus/lock.hpp`](../consensus/lock.hpp), Raft in [`consensus/raft.hpp`](../consensus/raft.hpp),
visibility timeouts and DLQs in [`messaging/work_queue.hpp`](../messaging/work_queue.hpp), the outbox
in [`messaging/outbox.hpp`](../messaging/outbox.hpp), backoff and token buckets in
[`reliability/resilience.hpp`](../reliability/resilience.hpp) and
[`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: one-off vs recurring, precision, what "run" means, guarantees, tenancy | Scope: a trigger service, not a compute platform |
| 5–10 | Estimates: schedules, fires/s, the top-of-hour herd, DB writes, concurrency | The herd as the capacity driver |
| 10–15 | API: schedules, policies, idempotency key; data model | Misfire, concurrency and time-zone policies in the API |
| 15–25 | Store, partitioned schedulers with leases, dispatch queue, executors | Clean separation of *when* from *run* |
| 25–45 | Deep dives: finding due work, ownership and fencing, execution semantics, herd and fairness, time | Fencing tokens, idempotency, jitter math, DST |
| 45–60 | Scale, failures, cost, monitoring missed runs | "Expected vs actual fires" as the SLI |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| One-off delayed tasks, recurring cron, or both? | One-offs are inserts; recurring needs next-fire computation |
| Precision: seconds or minutes? | Second precision forbids minute-bucket polling |
| What does "run" mean: call a webhook, enqueue a message, start a container? | The scheduler should trigger and track, not host arbitrary compute |
| Guarantee: at-least-once, at-most-once? | Exactly-once is impossible at the target; idempotency keys make duplicates harmless |
| Overlapping runs allowed? | Concurrency policy: allow, forbid, replace |
| What if the system was down at fire time? | Misfire policy: skip, fire once, fire all |
| Time zones? | DST creates missing and duplicate local times |
| Dependencies between jobs? | DAGs are a workflow engine: out of scope or a separate layer |

**Functional:**

1. Create, update, pause, resume, delete schedules: cron expression + time zone, fixed interval, or
   one-off at a time.
2. Targets: enqueue to a queue/topic, HTTP webhook (signed), or start a job on the batch platform.
3. Per-schedule policies: retries with backoff, timeout, concurrency, misfire, jitter window.
4. Run history and status; manual "run now"; long runs report heartbeats and completion.
5. Multi-tenant quotas and priorities.

**Non-functional:**

| Property | Target |
|---|---|
| Timeliness | p99 trigger lateness < 2 s, measured against the run's `next_fire_at` (which already includes its stable jitter offset, returned by the API); within the declared window for flexible schedules |
| Availability | 99.99% of runs triggered on time per month |
| Durability | An accepted schedule or one-off task is never lost (synchronously replicated store) |
| Semantics | At-least-once triggering; duplicates detectable by an idempotency key; `forbid` never runs two copies concurrently |
| Scale | 50M recurring schedules, 500M one-off tasks per day |

**Reading the targets:** p99 lateness < 2 s means that 99 of every 100 runs start less than 2 s
late. 99.99% on time allows 1 late run in 10,000, which is still 5 million runs a month here.

**Out of scope:** DAG orchestration (use a durable workflow engine on top; see
[`architecture`](../architecture/) sagas and workflows), the compute cluster itself
([`CI/CD platform`](28-ci-cd-platform.md) design).

---

## 2. Back-of-the-envelope estimates

**Assumptions:** 50M recurring schedules averaging one run per hour; 500M one-off tasks/day with an
average delay of one day; job definition 1 KB; run record 200 bytes; 30% of hourly schedules are
written for minute 0 of the hour.

**Average fire rate**

- Recurring: $50 \times 10^6 / 3{,}600\ \text{s} = 13{,}900$/s.
- One-off: $500 \times 10^6 / 86{,}400\ \text{s} = 5{,}800$/s.
- Total: **~20,000 fires/s** average.

**The top-of-hour herd**

- $0.3 \times 50\text{M} = 15\text{M}$ fires due at hh:00:00.
- Fired literally at once: 15M/s, impossible for any store.
- Spread over a 60 s window: $15\text{M} / 60 = 250{,}000$/s. Over 5 min: 50,000/s.
- Design point: default schedules (assume 1/3, 5M) get a **stable hash offset within 60 s**
  ($5\text{M}/60 = 83\text{k}$ per second) and flexible ones (10M) are placed over 5 minutes
  ($10\text{M}/300 = 33\text{k}$ per second). The herd lands **on top of the baseline**, which does
  not pause at hh:00: the other 70% of hourly schedules ($35\text{M}/3{,}600 = 9.7\text{k}$ per
  second) and the one-offs (5.8k/s). Peak in the first minute: $83 + 33 + 9.7 + 5.8 \approx$
  **~132,000 fires/s**, 6.6x the average. The offset is part of `next_fire_at`, so the 2 s lateness
  SLO is measured against it and nobody is surprised.
- Truly exact `hh:00:00` is a quota-limited opt-in (say 150k schedules). Firing them inside 2 s
  would add 75k fires/s × 4 row writes = 300k row writes/s on top of the herd. Instead their fire
  transactions are **pre-committed during the preceding minute** (run row + outbox row with
  `not_before = hh:00:00`; a pause or edit in that minute cancels the staged run), and the relay
  releases them at the instant: a dispatch burst of 75k/s for 2 s, not a store burst.

**Storage**

- Schedules: $50\text{M} \times 1\ \text{KB} = 50$ GB.
- Pending one-offs: Little's law, $L = \lambda W$: the number waiting ($L$) is the number arriving
  per second ($\lambda$) times the seconds each one waits ($W$). Here
  $5{,}800/\text{s} \times 86{,}400\ \text{s} = 500\text{M}$ pending × 1 KB = 500 GB.
- Run history: $20{,}000 \times 86{,}400 = 1.73$ billion runs/day × 200 bytes = 346 GB/day; 30 days
  = 10 TB (time-partitioned, TTL, outside the hot store).

**Writes per fire:** in one transaction, insert the run row, advance `next_fire_at`, insert an
outbox row (3 row writes); later, a completion update (1): **4 row writes per fire**. Peak:
$132\text{k} \times 4 = 528\text{k}$ row writes/s. At an assumed 20k row writes/s per primary with
batched transactions: $528 / 20 = 26.4$ → **27 shards**.

**Lookahead memory:** schedulers preload what is due in the next 60 s: at peak
$132\text{k} \times 60 = 7.9\text{M}$ entries × ~200 bytes = 1.6 GB across the scheduler fleet.

**Concurrency in flight:** most targets acknowledge in ~200 ms (enqueue, webhook 202), so in-flight
dispatches $= 132{,}000 \times 0.2 = 26{,}400$ at peak; long-running jobs run elsewhere and report
back.

**So what:** (1) the **herd**, not the average, sizes the store, and the fix is a product default
(jitter), not hardware; (2) the hot store holds only ~550 GB, so it is **write-rate bound**, not size
bound; (3) history is 20x bigger than live state and belongs in a separate cheap store.

---

## 3. API design

```json
POST /v1/schedules
Idempotency-Key: 6f1c2a90-7b6e-4d2b-9a55-0e3b1f6a7c11
{
  "name": "nightly-invoice-rollup",
  "cron": "0 2 * * *",
  "time_zone": "Europe/Berlin",
  "jitter_window_seconds": 300,
  "target": {"type": "queue", "queue": "billing-jobs", "payload": {"report": "invoices"}},
  "retry": {"max_attempts": 5, "initial_backoff_s": 10, "max_backoff_s": 600},
  "timeout_seconds": 3600,
  "concurrency_policy": "FORBID",
  "misfire_policy": "FIRE_ONCE",
  "priority": "NORMAL"
}

201 Created
{"schedule_id": "sch_01JD3K8Q7Z", "next_fire_at": "2026-11-19T01:02:17Z", "version": 1}
```

`next_fire_at` is 02:02:17 Berlin time (01:02:17 UTC): 02:00 plus this schedule's stable hash
offset inside its 300-second window.

**One-off task:** `POST /v1/tasks {"run_at": "2026-11-18T18:30:00Z", "target": ..., "dedupe_key":
"order-881-reminder"}`. The `dedupe_key` makes task creation idempotent for 24 hours.

**What the target receives** (every attempt of one run carries the same run id):

```json
{"run_id": "run_sch_01JD3K8Q7Z_20261119T010217Z", "schedule_id": "sch_01JD3K8Q7Z",
 "scheduled_for": "2026-11-19T01:02:17Z", "attempt": 2, "fencing_token": 48121,
 "payload": {"report": "invoices"}}
```

Long-running targets call `POST /v1/runs/{run_id}:heartbeat` (extends the lease) and
`POST /v1/runs/{run_id}:complete {"status": "SUCCEEDED", "fencing_token": 48121}`.

Other endpoints: `GET /v1/schedules/{id}/runs?page_token=...` (keyset pagination by
`scheduled_for`), `PATCH /v1/schedules/{id}` with `If-Match: version` (optimistic concurrency),
`POST /v1/schedules/{id}:pause`, `:resume`, `:run-now`.

**Errors:** `400` invalid cron or time zone; `409` version conflict; `429` tenant quota (schedules,
fires per minute); webhook targets get HMAC-signed requests with timestamps
([`api_design`](../api_design/) webhooks).

---

## 4. Data model and storage choice

**Store:** a sharded relational database (or a distributed SQL store) because the fire transaction
must atomically insert a run, advance the trigger and write the outbox, and uniqueness of
`(schedule_id, scheduled_for)` is the backbone of deduplication. 1,024 logical partitions
(`hash(schedule_id) mod 1024`) mapped onto 27 physical shards (~38 partitions each), each primary + 2 synchronous
replicas.

```sql
CREATE TABLE schedules (
  schedule_id   VARCHAR(32) PRIMARY KEY,
  tenant_id     VARCHAR(32) NOT NULL,
  partition_id  SMALLINT NOT NULL,          -- hash(schedule_id) mod 1024
  spec          JSON NOT NULL,              -- cron, tz, target, policies
  state         VARCHAR(10) NOT NULL,       -- ACTIVE, PAUSED, DELETED
  next_fire_at  TIMESTAMP(3),               -- UTC, includes jitter offset
  owner_epoch   BIGINT NOT NULL DEFAULT 0,  -- fencing: last lease epoch that wrote it
  version       INT NOT NULL,
  INDEX due_idx (partition_id, state, next_fire_at)
);
CREATE TABLE runs (
  schedule_id   VARCHAR(32), scheduled_for TIMESTAMP(3),
  run_id        VARCHAR(64) NOT NULL,
  state         VARCHAR(12) NOT NULL,       -- DISPATCHED, RUNNING, SUCCEEDED, FAILED, TIMED_OUT
  attempt       SMALLINT NOT NULL,
  lease_until   TIMESTAMP(3), fencing_token BIGINT,
  PRIMARY KEY (schedule_id, scheduled_for)  -- one row per run: duplicate fires collide here
);
CREATE TABLE outbox (id BIGINT AUTO_INCREMENT PRIMARY KEY, partition_id SMALLINT, message JSON);
```

One-off tasks are rows in `schedules` with no cron and `next_fire_at = run_at`, deleted (or
moved to history) after completion.

| Access pattern | Query | Index |
|---|---|---|
| Load due work for an owned partition | `WHERE partition_id = ? AND state = 'ACTIVE' AND next_fire_at < now() + 60s` | `due_idx` |
| Fire a run | Insert `runs`, update `next_fire_at` with `WHERE owner_epoch <= ?`, insert outbox | PK + conditional update |
| Heartbeat / complete | Update `runs` where `fencing_token = ?` | PK |
| Run history for a schedule | Recent from `runs`, older from the history store | PK prefix |

**Run history** older than 7 days moves to a time-partitioned columnar store / object storage
(10 TB per 30 days) where dropping a day is a file delete.

---

## 5. High-level design

```mermaid
flowchart LR
    Client["Tenants<br/>API and SDK"] --> API["Schedule API<br/>validate, quotas, compute next fire"]
    API --> DB["Job store<br/>1,024 partitions on 27 shards"]
    Coord["Coordination service<br/>etcd, Raft"] -->|"partition leases + epochs"| Sch["Scheduler nodes<br/>timing wheel per owned partition"]
    Sch -->|"load due in next 60 s"| DB
    Sch -->|"fire txn: run row, next fire, outbox"| DB
    DB -->|"outbox relay"| DQ["Dispatch queue<br/>per priority, per tenant fairness"]
    DQ --> Ex["Executors<br/>rate limits, timeouts, retries"]
    Ex --> T1["Tenant queues"]
    Ex --> T2["Webhooks, signed"]
    Ex --> T3["Batch platform"]
    T3 -.->|"heartbeat, complete"| API
    Ex -->|"status"| DB
    DB -->|"CDC"| Hist["Run history<br/>columnar, TTL"]
    Mon["Missed-run detector<br/>expected vs actual"] --> DB
```

- **Schedule API** validates cron and time zone, computes the first `next_fire_at` (with the
  schedule's stable jitter offset), enforces quotas, and writes the row.
- **Coordination service** grants each scheduler node leases on a set of partitions, each with a
  monotonically increasing epoch used as a fencing token ([`consensus/lock.hpp`](../consensus/lock.hpp)).
- **Scheduler nodes** load due rows for their partitions every few seconds into an in-memory
  timing wheel; at fire time they run the fire transaction; nothing else talks to targets.
- **Outbox relay** publishes committed fires to the **dispatch queue** (the dual write between DB
  and queue is the classic bug, [`messaging`](../messaging/) section 12).
- **Executors** consume, apply per-tenant rate limits, invoke the target with a timeout, and record
  outcomes; failed attempts become retry triggers with exponential backoff and jitter.
- **Missed-run detector** independently computes which runs should have fired and checks that each
  has a run row.

**Critical path: firing a run**

```mermaid
sequenceDiagram
    participant S as Scheduler, epoch 17
    participant DB as Job store shard
    participant R as Outbox relay
    participant Q as Dispatch queue
    participant E as Executor
    participant T as Target queue
    S->>S: wheel tick, schedule due at 01:02:17
    S->>DB: BEGIN, insert run, next_fire_at to next day if owner_epoch <= 17, outbox row, COMMIT
    DB-->>S: committed
    R->>DB: read new outbox rows
    R->>Q: publish run message
    Q->>E: deliver, visibility timeout 60 s
    E->>T: enqueue payload with run_id as idempotency key
    T-->>E: accepted
    E->>DB: run state DISPATCHED to SUCCEEDED
    E->>Q: ack
```

If the scheduler crashes after commit, the outbox still publishes. If the executor crashes before
the ack, the queue redelivers and the target dedupes by `run_id`.

---

## 6. Deep dives

### 6.1 Finding due work

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Poll the DB index | `SELECT ... WHERE next_fire_at <= now() FOR UPDATE SKIP LOCKED` by every worker | Simple, transactional | Lock contention and index churn at 132k/s; lateness = poll interval | Quartz-like, < 1k fires/s |
| Redis sorted set | Score = fire time; pop range | Fast, simple | Durability depends on Redis persistence; one key per shard is hot | Moderate scale with replay from DB |
| Time buckets | Rows keyed by (minute bucket, shard); scan the current bucket | Sequential scans, no global index | Minute granularity unless buckets are seconds; late inserts into past buckets | Wide-column stores |
| Broker delay feature | Enqueue with a delay | No scheduler code | Short maximum delays (SQS: 15 min) | Short retries |
| Lookahead + in-memory timing wheel | Owner loads the next 60 s from the index, fires from RAM | Sub-second precision; DB sees one range scan per partition per few seconds | Needs ownership (6.2); late inserts must be pushed to the owner | Large scale |

**Numbers.** Polling 1,024 partitions every 2 s is 512 indexed range scans/s cluster-wide,
regardless of fire rate; the wheel holds ~7.9M entries at peak (1.6 GB fleet-wide). A schedule
created for "in 10 seconds" lands inside an already-loaded window, so the API also sends it to the
owning scheduler (best effort; the next scan catches it within 2 s).

**Choice:** durable index + lookahead + hierarchical timing wheel (O(1) insert and tick). The wheel
works like a clock face with 60 one-second slots: a job due in 47 s goes into slot (now + 47) mod
60, which is one step however many jobs wait, and every second the scheduler fires one slot.
"Hierarchical" means that later jobs wait on a second wheel with one slot per minute.

### 6.2 Ownership: exactly one scheduler per partition

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Single leader (consensus-elected) | One node fires everything; state in a replicated log | Simplest reasoning | One node's throughput; failover pause | Thousands of jobs (Google's cron design) |
| Partition leases with fencing | Coordination service leases partitions to nodes; epoch checked by the DB | Horizontal scale; safe under pauses | Failover gap = lease TTL | Large scale |
| Everyone races, DB dedupes | All nodes try; unique key on `(schedule_id, scheduled_for)` picks one | No coordination | N times the DB load | Small clusters |
| Consistent hashing over gossip | Nodes agree on ownership by membership | No central service | Split views fire twice | Only with DB dedupe as a backstop |

**Why fencing.** A scheduler can pause (GC, VM migration) after its lease expires and wake up
believing it still owns the partition. [`consensus`](../consensus/) section 13 measured it: with
leases only, 66 of 1,018 acknowledged updates were lost; fencing every access lost 0. Here, the fire
transaction updates a schedule only `WHERE owner_epoch <= :my_epoch` and sets
`owner_epoch = :my_epoch`. Once the new owner (epoch 18) has fired a row, a woken owner with 17
updates zero rows and aborts; if both race on the same occurrence first, the `runs` primary key
`(schedule_id, scheduled_for)` lets only one transaction commit.

**Failover math.** Lease TTL 10 s, renewal every 3 s. A dead node's partitions are re-leased after ≤
10 s, the new owner scans its lookahead (~100 ms per partition), and fires overdue runs immediately:
worst-case lateness ≈ 10–11 s for runs due during the gap. With 32 schedulers and one failure per
node per month, affected partitions are ~1/32 of the fleet for ~10 s per failure: expected late runs
per month $\approx 32 \times 20{,}000/\text{s} \times 10\ \text{s} / 32 = 200{,}000$ of 52.6
billion, $4 \times 10^{-6}$, comfortably inside the 99.99% on-time SLO. The 32 cancels: twice as
many schedulers fail twice as often, but each failure stops half as many runs.

**Choice:** 1,024 partition leases from etcd ([`consensus/raft.hpp`](../consensus/raft.hpp) is the toy),
fencing epochs checked by the store, unique run keys as the backstop.

### 6.3 Execution semantics: at-least-once, made harmless

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Mark, then fire (at-most-once) | Commit run row, then dispatch without retry | Never twice | Crash between loses the run | Non-idempotent, skippable jobs |
| Fire, then mark (at-least-once) | Dispatch, then record | Never lost | Duplicate after crash | Idempotent targets |
| Outbox + idempotency key | Commit run + outbox atomically; relay publishes; target dedupes by `run_id` | Never lost; duplicates detectable | Targets must dedupe | Default |
| Leases with heartbeats + fencing token | Running attempt holds a lease; target rejects older tokens | Safe `FORBID` concurrency, recovers stuck runs | Targets must check tokens | Long-running jobs |

**Mechanics.** The executor receives a run with a visibility timeout
([`messaging/work_queue.hpp`](../messaging/work_queue.hpp)); for long runs it hands off to the batch
platform and the run's lease is extended by heartbeats. If heartbeats stop for longer than the
lease, the run is marked `TIMED_OUT` and retried with a **new fencing token**; a zombie attempt that
reports later presents the old token and is rejected. `FORBID` means "do not fire a new run while a
run with an unexpired lease exists" (the next fire is skipped or delayed per policy); `REPLACE`
cancels the old attempt by bumping the token.

**Retries:** exponential backoff with full jitter (`backoff()` in
[`reliability/resilience.hpp`](../reliability/resilience.hpp)), max attempts, then the run moves to a
per-tenant DLQ visible in the UI. Full jitter means: before retry $k$ = 0, 1, 2, ..., wait a random
time between 0 and the smaller of a cap and $\text{base} \times 2^k$. Retries are themselves
triggers in the store, so a retry survives a scheduler crash.

**Choice:** outbox + idempotency key for every target; leases and fencing tokens for long runs.
Document the contract: "you may receive a run more than once; dedupe on `run_id`".

### 6.4 The top-of-hour herd, fairness and protecting downstream systems

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Fire exactly on time | No spreading | Predictable | 15M/s spikes; downstream DBs hammered | Never as a default |
| Random jitter per run | Random delay in a window each time | Spreads load | Run times move every period | One-offs |
| Stable hash jitter | Offset = hash(schedule_id) mod window, the remainder of a division: 7,384,219 mod 300 = 19, so this job always starts 19 s after the hour | Spread and predictable per job (Jenkins' `H` cron syntax) | Job owners must accept an offset | Default for recurring |
| Flexible windows | Tenant declares "any time within N minutes"; scheduler places the run | Lets the scheduler level load | API concept to teach | Batch-type work |
| Admission control at dispatch | Per-tenant token buckets, priority queues, weighted fair dequeue | Protects shared targets and tenants from each other | Delays low-priority work | Always |

**Numbers.** 15M due at hh:00: unspread is impossible; 60 s stable jitter for default jobs and 5-minute
flexible windows for the rest bring the herd to ~116k/s, ~132k/s with the baseline that keeps
firing underneath, and the few exact-time opt-ins are pre-staged
(section 2). Downstream matters too: if 20,000
tenants' jobs all query a shared database at 02:00, the scheduler is the load generator behind that
database's outage. Per-tenant concurrency caps and token buckets
([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)) bound it; shuffle-sharded dispatch
queues ([`reliability/shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp)) stop one tenant's
backlog from delaying everyone.

**Choice:** stable hash jitter by default (exact-time opt-in with quota), flexible windows for batch
work, per-tenant fair queuing and rate limits at dispatch, priorities with a minimum share so low
priority never starves.

### 6.5 Time: cron, time zones, DST and misfires

| Case | Problem | Policy |
|---|---|---|
| Spring forward (02:00–03:00 does not exist) | `30 2 * * *` has no instant that day | Fire at the next valid instant (03:00), documented |
| Fall back (01:00–02:00 happens twice) | `30 1 * * *` matches two instants | Fire once, on the first occurrence |
| Fixed intervals ("every 6 h") | Should not shift with DST | Compute in UTC |
| Scheduler outage of 2 hours | Many fires missed | `misfire_policy`: `SKIP`, `FIRE_ONCE` (one catch-up run), `FIRE_ALL` (bounded, e.g. max 100) |
| Host clock skew | Early or late fires | Fire on scheduler time disciplined by NTP; fencing, not clocks, provides safety |
| Time-zone database updates | Rules change by law | Store the zone name, not an offset; recompute `next_fire_at` after tzdata updates |

---

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x schedules (500M) | 1.3M fires/s at the herd; ~270 shards | More partitions (pre-split at 1,024, move to 8,192); push more tenants to flexible windows; batch fire transactions |
| 10x one-off tasks | Index churn from insert-then-delete | Time-bucketed one-off tables dropped per hour instead of row deletes |
| Multi-region | Region loss stops schedules | Home region per tenant with async replica; on failover, the new region fires with `misfire_policy` and targets dedupe on `run_id` (duplicates near the failover point are expected) |
| Workflows | Teams chain jobs with sleeps | Offer a durable workflow engine (Temporal-style) and let the scheduler only start workflows |

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Scheduler node dies | Lease expiry | Partitions re-leased within 10 s | Runs ≤ ~11 s late |
| Paused scheduler wakes up | Fencing epoch mismatch | Conditional update writes 0 rows; abort | None |
| DB shard primary fails | Replica promotion | Synchronous replica, no lost commits; fires on that shard pause seconds | Late runs on 1/27 of partitions |
| Outbox relay stalls | Outbox age | Restart; relays are stateless | Runs late, none lost |
| Executor crash mid-dispatch | Visibility timeout | Redelivery; target dedupes | Possible duplicate |
| Target down | Error rate per target | Retries with backoff, circuit breaker per target, DLQ | Delayed or DLQ'd runs |
| Herd overload | Dispatch queue depth, lateness | Admission control, priority shedding | Low-priority runs late |
| Missed run (bug) | Missed-run detector | Page; backfill per misfire policy | Detected in minutes |
| Coordination service down | Lease renewals fail | Owners keep firing with their last epoch; no lease moves until it returns | None, unless a scheduler also dies (its partitions wait) |

The last row is deliberate static stability: if the coordination service is truly down, nobody can
obtain a newer epoch; if only this scheduler is cut off, the new owner's higher epoch and the `runs`
key still fence it in the store. Either way continuing is safe, and stopping all firing because the
lock service is unreachable would turn a control-plane outage into a data-plane outage.

---

## 9. Security, privacy and abuse

- **Least privilege targets:** the scheduler invokes targets with a per-schedule identity (signed
  tokens for queues, HMAC-signed webhooks with timestamps), never with a platform super-credential.
- **SSRF:** webhook URLs are validated against allow-lists; no internal metadata endpoints.
- **Payload secrets:** reference secrets by name (resolved at dispatch from a secrets manager), never
  store them in `spec`.
- **Abuse:** quotas on schedules, fires per minute, minimum interval (e.g. 1 minute unless approved),
  and exact-time schedules; a tenant cannot create a DDoS engine.
- **Audit:** every create, change, pause and manual run is logged; payment and deletion jobs need review.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Runs fired within 2 s of `next_fire_at` (or inside the window, flexible) / runs expected | 99.99% per month |
| Runs expected but never fired (missed-run detector) | 0; any is a page |
| Duplicate deliveries per million runs (same `run_id` delivered twice) | < 100 |
| Schedule API availability | 99.95% |
| Dispatch-to-target latency | p99 < 1 s (excluding target time) |

The key idea from Google's cron work: **monitor expected fires against actual fires**, independently
of the scheduler's own view. Dashboards: lateness histogram (merge histograms, not percentiles:
[`observability/sketches.hpp`](../observability/sketches.hpp)), fires/s vs forecast herd, leases per
node and rebalances, outbox age, dispatch queue depth per priority and tenant, retries and DLQ
inflow, per-target error rates. Burn-rate alerts (error rate ÷ allowed error rate) on the on-time
SLO ([`observability/slo.hpp`](../observability/slo.hpp)).

---

## 11. Cost

Assumed list prices: database node (16 vCPU, 128 GB, NVMe) about \$1.50/hour; general compute
(16 vCPU, 32 GB) about \$0.70/hour; object storage \$0.023/GB-month.

| Item | Arithmetic | Monthly |
|---|---|---|
| Job store | 27 shards × 3 nodes × \$1.50 × 730 | \$88,700 |
| Schedulers | 32 × \$0.70 × 730 | \$16,400 |
| Executors and outbox relays | 40 × \$0.70 × 730 | \$20,400 |
| Dispatch queue (6 brokers) | 6 × \$1.50 × 730 | \$6,600 |
| Coordination service (3–5 small nodes) and API | ~10 × \$0.70 × 730 | \$5,100 |
| Run history | 10,000 GB × \$0.023 | \$230 |
| **Total** | | **≈ \$137,000** |

Per fire: $20{,}000/\text{s} \times 2{,}628{,}000\ \text{s} = 52.6$ billion fires/month, so
\$137,000 / 52,560 million = **\$2.6 per million fires**. A managed scheduler priced around \$1 per
million invocations would be cheaper on infrastructure alone; building is justified by requirements
(fencing tokens, custom fairness, integration) or by negotiating leverage, not by the bill.

**Levers:** the store is 65% of the bill and is sized by the herd, so widen default jitter windows
(every 2x wider window halves the herd's share of peak writes; the ~15.5k/s baseline stays); batch
fire transactions per partition per tick (fewer commits, same rows); move one-off tasks to
time-bucketed tables dropped wholesale; keep history out of the hot store. The first lever works
because rate = jobs / window: 5M jobs in 60 s are 83k/s, in 120 s they are 42k/s.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope and requirements | Cron table + workers | Separates triggering from execution; policies for concurrency, misfire, retries | Defines the contract with targets (at-least-once + `run_id`) and what is explicitly not a scheduler problem (workflows, compute) |
| Data and storage | Jobs table polled by workers | Partitioned store, due index, outbox, unique run key | Hot store sized by the herd, history in cheap storage, one-offs in droppable time buckets |
| Scaling | More workers | Partition leases, timing wheel lookahead | Herd shaped by API defaults (stable jitter, flexible windows), not by hardware |
| Failure handling | Retries | Leases, fencing epochs, visibility timeouts | Fencing in the store so schedulers stay statically stable when the lock service fails; missed-run detection independent of the scheduler |
| Cost and operability | Machine count | \$ per million fires | Build vs managed scheduler; the scheduler as a load generator for the whole company |
| Evolution | Add features | DST and misfire semantics | Path to durable workflows, multi-region home regions, migration from legacy cron hosts with dual-run comparison |

**Principal-only insights:**

- **The scheduler is the company's biggest synchronized load generator.** Its defaults (exact time
  vs jitter) decide whether every database in the company sees a spike at 02:00. Make stable
  jitter the default and exact time a quota-limited opt-in.
- **Exactly-once is a contract, not a feature.** Promise at-least-once with a stable `run_id` and a
  fencing token, measure duplicates as an SLI, and make idempotency easy for targets (SDK helpers).
- **Silence is the dangerous failure.** A scheduler that stops firing produces no errors. An
  independent "expected vs actual" detector is the most important monitor in the design.
- **Time semantics are product decisions.** DST, misfire and concurrency policies must be explicit
  in the API, because every implicit choice surprises someone (a payroll job running twice on the
  fall-back night).
- **Migrations from cron hosts are the real project.** Thousands of crontabs on pets: import, run
  both in shadow mode (new system records "would have fired"), compare, then cut over per team.

---

## 13. Common mistakes and red flags

- Every worker polling `SELECT * FROM jobs WHERE next_run <= now()` at 132k fires/s.
- A single leader with no plan for its throughput or failover gap.
- Leader election with leases but no fencing token (double fires after a GC pause).
- Writing to the DB and the queue separately (dual write) instead of an outbox.
- Claiming exactly-once execution.
- Ignoring the top-of-hour herd and DST.
- Running tenant code inside the scheduler process.
- No missed-run monitoring; only error-rate alerts.

---

## 14. Follow-up questions

1. **How do you guarantee a job never runs twice at the same time?**

   <details><summary>Answer</summary>

   With `FORBID`, a new run is created only if no run of that schedule holds an unexpired lease
   (checked in the fire transaction). The running attempt renews its lease with heartbeats and
   carries a fencing token; if it is declared dead and a new attempt starts with a higher token,
   the target must reject the old token. Without fencing at the target, "never concurrent" cannot
   be guaranteed under pauses.

   </details>

2. **The scheduler was down for 2 hours. What happens to missed runs?**

   <details><summary>Answer</summary>

   On recovery each owner finds rows with `next_fire_at` in the past and applies the schedule's
   misfire policy: `SKIP` advances to the next future time, `FIRE_ONCE` runs one catch-up then
   advances, `FIRE_ALL` runs each missed occurrence up to a cap. Catch-up runs go through the same
   admission control so recovery does not create a second herd.

   </details>

3. **Why not just use Kubernetes CronJobs?**

   <details><summary>Answer</summary>

   For a few thousand cluster-local jobs they are fine. At 50M schedules across tenants you need
   per-tenant quotas and fairness, second-level timeliness at the herd, one-off tasks, cross-cluster
   targets, run history and an idempotency contract. CronJob's own documentation warns runs can be
   duplicated or skipped, and the controller refuses to start a job at all once it counts more
   than 100 missed schedules (unless `startingDeadlineSeconds` bounds the count).

   </details>

4. **How would you support job dependencies (B after A)?**

   <details><summary>Answer</summary>

   Not in the trigger path. The scheduler starts a workflow; a durable workflow engine
   (Temporal/Cadence-style, [`architecture`](../architecture/)) owns the DAG, retries and state.
   Simple "on success of A, trigger B" can be a completion hook that creates a one-off task with
   a dedupe key derived from A's `run_id`.

   </details>

5. **How do you handle a one-off task scheduled 3 seconds from now?**

   <details><summary>Answer</summary>

   It is committed to the store, then pushed to the owning scheduler's wheel through a direct RPC.
   If that push is lost, the next lookahead scan (every 2 s) loads it, so worst-case lateness is
   about one scan interval.

   </details>

6. **How do you rebalance partitions when adding scheduler nodes?**

   <details><summary>Answer</summary>

   The coordinator moves leases gradually: the old owner stops firing a partition and releases it,
   the new owner acquires with a higher epoch, loads the lookahead, and fires. During the
   hand-off overdue runs fire immediately on the new owner; fencing epochs make an overlap
   harmless.

   </details>

7. **A tenant's webhook is down and their retries pile up. How do you protect others?**

   <details><summary>Answer</summary>

   Per-target circuit breakers (stop calling after consecutive failures, probe periodically),
   per-tenant concurrency caps and token buckets, shuffle-sharded dispatch queues so the backlog
   affects few other tenants, and a DLQ after max attempts with alerts to the tenant.

   </details>

8. **How do you migrate 10,000 crontab entries from legacy hosts?**

   <details><summary>Answer</summary>

   Parse and import them as paused schedules with the host's time zone, run in shadow mode (record
   would-fire events and compare with the legacy host's logs for a week), fix discrepancies (DST,
   environment), then cut over per team: enable in the new system and remove from the host in one
   change, keeping a rollback.

   </details>

9. **How do you make the system multi-region?**

   <details><summary>Answer</summary>

   Assign each tenant a home region that fires its schedules; replicate the store asynchronously.
   On region loss, promote the replica elsewhere and fire with misfire policies. Runs near the
   failover point may fire twice (once before the loss, once after promotion), which the `run_id`
   contract absorbs. Synchronous cross-region commits would add 70+ ms to every fire transaction
   and hold row locks that long, cutting per-shard throughput at the herd.

   </details>

### Variants to practice

1. **A trading-operations tenant needs 200,000 schedules fired at their exact instant, no jitter, with p99 lateness under 50 ms.**

   <details><summary>What changes</summary>

   Stable jitter, the design's main herd control, is forbidden, and the 2 s SLO shrinks 40x: 200,000
   runs released within 50 ms is a burst of 4M releases/s, which no outbox relay, queue and executor
   chain (dispatch p99 < 1 s) can deliver. The decision that flips is where the instant is enforced:
   extend section 2's pre-staging so the run row and the dispatch message are committed and
   *delivered* to executors during the preceding minute with `not_before`, and each executor
   releases from a local timing wheel, so the release is a local timer across, say, 100 executors at
   40k/s each. The 10 s lease failover gap now exceeds the SLO by 200x, so each partition gets a hot
   standby holding the same staged messages, and both may release. What makes that double release
   safe is the target **deduplicating on `run_id`** (the idempotency contract of 6.3,
   [`messaging`](../messaging/) section 8), not fencing: both copies are the same run with the same
   token, so a fencing check would accept both; fencing only stops a deposed owner from writing new
   state to the store.
   Executor clocks become part of the SLO: NTP's few-ms error is acceptable, an unsynchronised host
   is not.

   </details>

2. **The targets are legacy systems (a bank file transfer, a bulk SMS gateway) that cannot deduplicate, and a duplicate run is worse than a missed one.**

   <details><summary>What changes</summary>

   The contract of 6.3, at-least-once with "dedupe on `run_id`", is void, so the semantics flip to
   at-most-once per run: the executor commits `DISPATCHING` before calling the target, and any
   crash, timeout or redelivery after that point moves the run to `UNKNOWN` instead of retrying, the
   same unknown-outcome state as a PSP timeout in the [`payment system`](17-payment-system.md).
   `UNKNOWN` runs are resolved by a status query if the target has one, otherwise by a human queue,
   and the missed-run detector now feeds that queue rather than auto-backfilling. Automatic retries,
   `FIRE_ALL` misfire catch-up and the multi-region failover of section 7 (which expects duplicates
   near the failover point) are all disabled for these schedules. The durable fix is an idempotency
   proxy in front of each legacy target that records `run_id` in the target's own failure domain,
   turning the problem back into the default design ([`messaging`](../messaging/) section 8).

   </details>

3. **One-off timers grow to 50 billion a day (a messaging product's "send later" and expiry timers) with delays from seconds to 30 days.**

   <details><summary>What changes</summary>

   That is $5 \times 10^{10} / 86{,}400 = 579{,}000$ fires/s on average; at 4 row writes per fire
   the relational store needs 2.3M row writes/s, plus the insert that created each timer and the
   delete that retires it, and Little's law with a 1-day mean delay keeps 50 billion pending timers,
   50 TB at 1 KB each. The decision that flips is the store and its index: a mutable `due_idx`
   B-tree with insert-then-delete churn gives way to append-only time buckets in an LSM or
   wide-column store keyed by (bucket, shard), the time-bucket row of 6.1
   ([`storage_engines`](../storage_engines/)). Use a hierarchical wheel on disk: far-future timers
   sit in day buckets and are re-bucketed into minute buckets as they approach, so only the near
   window is ever scanned, and expired buckets are dropped as files, not rows. Payloads move to a
   blob or log with only a pointer in the bucket, and cancellation becomes a tombstone keyed by
   timer id ([`partitioning`](../partitioning/)).

   </details>

4. **Tenants require that a schedule keeps firing within 2 s even if its home region is lost, and never fires twice.**

   <details><summary>What changes</summary>

   Follow-up 9's answer, async replication with duplicates near failover, now fails both halves of
   the requirement. The decision that flips is replication of the fire transaction: the run row and
   the partition's ownership must commit through a consensus group spanning three regions, so a
   surviving majority knows exactly which runs fired ([`consensus`](../consensus/) section 10).
   Every fire commit now waits a cross-region round trip, 70+ ms with row locks held, so batch all
   runs due in a partition's 100 ms tick into one commit (about 13 runs per partition per tick at
   the 132k/s peak) to keep the 528k row writes/s affordable. The 10 s lease TTL must drop to about
   a second to meet the 2 s RTO, which makes WAN jitter a false-failover risk; make the firer the
   Raft leader of the partition so ownership and commit are the same mechanism and a deposed leader
   simply cannot commit a fire. Be precise about what "never fires twice" now means: each run is
   **committed** exactly once, but **delivery** to the target stays at-least-once (a firer that
   crashes after sending and before recording the ack is retried by its successor), so targets
   still dedupe on `run_id`; promise "one run per scheduled instant", not "one delivery".

   </details>

---

## 15. Real-world references

- **Google:** Štěpán Davidovič and Kavita Guliani, "Reliable Cron across the Planet", ACM Queue,
  2015, also the Google SRE book chapter "Distributed Periodic Scheduling with Cron" (2016): a
  Paxos-replicated cron service where only the leader launches jobs, state is recorded in the
  replicated log around each launch, and the design discusses the trade-off between skipping and
  double-launching non-idempotent jobs.
- **Kubernetes CronJob** documentation: `concurrencyPolicy` (Allow, Forbid, Replace),
  `startingDeadlineSeconds`, the 100-missed-schedules limit, and the advice that jobs be idempotent.
- **Quartz Scheduler:** clustered JDBC job store coordinating nodes through database row locks;
  explicit misfire instructions.
- **Apache Airflow** (started at Airbnb in 2014, open-sourced 2015): DAG scheduling; Airflow 2.0 (2020) made the
  scheduler highly available using database row locks (`SKIP LOCKED`).
- **Uber Cadence** and its fork **Temporal**: durable timers and workflow execution, the layer to
  put dependencies in ([`architecture`](../architecture/) workflows).
- **Meta FOQS:** "FOQS: Scaling a distributed priority queue", Meta Engineering, 2021: a sharded
  MySQL-backed queue with priorities and delayed delivery.
- **AWS EventBridge Scheduler** (2022): managed one-time and recurring schedules with flexible time
  windows, retries and dead-letter queues; **Amazon SQS** delay queues (maximum delay 15 minutes).
- **Jenkins** cron `H` syntax: a hash of the job name spreads "hourly" jobs across the hour, the
  stable-jitter idea of deep dive 6.4.
- **Slack:** "Scaling Slack's Job Queue", 2017: the job queue backlog outage and the Kafka-fronted
  redesign ([`messaging`](../messaging/) case study).
