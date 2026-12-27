# Design \<X>

> **Asked at:** \<types of companies> · **Difficulty:** ★☆☆ / ★★☆ / ★★★ · **Time:** 45–60 min
> **Concepts:** \<links to the modules used, e.g. [`caching`](../caching/), [`partitioning`](../partitioning/)>
> **Prerequisite reading:** \<module sections to know first, e.g. [`../messaging/`](../messaging/) on delivery semantics>

How to use this skeleton: copy it, start a 45-minute timer, and fill it in from a blank page in
the order of section 0. Write numbers, not adjectives. Leave a section half-done rather than
overrun the clock; write "ran out here" and move on. Then compare with the reference doc and the
rubric in [`README.md`](README.md) section 11.

## 0. The 45-minute plan

Fill in the right-hand columns *for this problem* before you start: what is the hard part, and
where will you spend the deep-dive time?

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: users, top 3–4 features, non-goals, scale, NFRs | \<the requirement that shapes this design> |
| 5–9 | Estimate: QPS avg/peak, storage, bandwidth, cache, machines | \<the number that drives a decision here> |
| 9–15 | API and data model: critical calls, keys, access patterns | \<the key choice that matters> |
| 15–25 | High-level design: walk one write and one read | \<the core flow working end to end> |
| 25–40 | Deep dives: \<hard part 1>, \<hard part 2> | \<options, numbers, choice, revisit trigger> |
| 40–45 | Wrap-up: failures, SLOs, cost, 10x, migration | \<top risk and first alert> |

## 1. Clarify the problem

**Questions to ask, and why each matters** (five or six, grouped, each with your proposed default):

| Question | Why it matters | Assumed answer |
|---|---|---|
| Who are the users and what are the top actions? | Defines the core flows | |
| How many users (DAU), and actions per user per day? | Drives QPS and storage | |
| Read-heavy or write-heavy? Peak vs average? | Drives caching and precomputation | |
| What latency, availability and durability do users need? | Sets the SLOs | |
| What consistency does each read path need? | Picks replication and caching strategy | |
| What is the worst day (spike, outage, abuse)? | Surfaces the failure requirements | |

**Functional requirements:** the 3–4 features you will design, as verbs ("user uploads ...").

**Non-functional requirements** (each with a number and its consequence):

- Latency: p50 / p99 for the critical path, and what that rules out.
- Availability: the target, and the downtime per month it allows.
- Durability: what must never be lost.
- Consistency: per read path (for example read-your-writes for the author, bounded staleness for
  everyone else).

**Explicitly out of scope:** what you are cutting so the deep dive fits, said out loud.

## 2. Back-of-the-envelope estimates

Show every step with units; round aggressively; end each line with the decision it drives.

| Quantity | Arithmetic | Result | So ... |
|---|---|---|---|
| Writes per second (avg / peak) | DAU × writes/user/day ÷ 86,400 × peak factor | | |
| Reads per second (avg / peak) | | | |
| Storage per year (with replication) | writes/day × bytes × 365 × replicas | | |
| Bandwidth in / out | QPS × bytes × 8 | | |
| Cache size | hot fraction × working set | | |
| Machines per tier | peak ÷ (per-machine QPS × utilization), zone loss, N+2 | | |

Name the dominant resource (compute, storage, egress, memory, GPUs) and where the estimate is
most fragile. Cheat-sheet numbers: [`README.md`](README.md) section 5.

## 3. API design

List only the calls that matter (3–5). For each: method and path (or RPC), request, response,
and the properties below.

| Call | Request | Response | Notes |
|---|---|---|---|
| | | | idempotency key? |
| | | | cursor pagination? |
| | | | |

- **Idempotency:** which calls are retried, and how duplicates are detected and replayed.
- **Pagination:** cursor (keyset) or offset, and why.
- **Auth and rate limits:** who may call it, per-user or per-tenant quotas, the 429 behaviour.
- **Errors:** the error model and which errors are retryable.
- **Async work:** long-running operations (202 + status resource, webhooks, or push).

## 4. Data model and storage choice

**Entities and keys** (schema or key layout for each):

| Entity | Key / partition key | Important fields | Store |
|---|---|---|---|
| | | | |

**Access patterns** (write this table *before* choosing the store):

| Access pattern | Frequency | Key used | Index needed | Store |
|---|---|---|---|---|
| | | | | |

- Which store and why: the property you need, the alternative you rejected and its cost.
- Partition key: how it spreads load, which query it makes expensive, the hot-key risk.
- Indexes: what each costs on writes.
- Source of truth vs derived data (caches, search indexes, counters) and how they stay in sync.

## 5. High-level design

Replace the boxes below with your own components; label each with its role and key property.

```mermaid
flowchart LR
    C["Client"] --> LB["Load balancer"]
    LB --> API["API service<br/>stateless"]
    API --> CA["Cache"]
    API --> DB["Source of truth"]
    API --> Q["Queue or log"]
    Q --> W["Workers"]
    W --> DB
```

The critical write path, step by step:

```mermaid
sequenceDiagram
    participant C as Client
    participant A as API
    participant D as Store
    participant Q as Log
    C->>A: write request with idempotency key
    A->>D: conditional write and outbox row
    D-->>A: committed
    A-->>C: 201 Created
    D->>Q: relay publishes the event
```

Walk-through: one paragraph per component (what it does, what state it holds, how it scales),
then walk one write and one read end to end with the numbers from section 2.

## 6. Deep dives

Pick the 2–3 genuinely hard parts (not the load balancer). For each:

### 6.1 \<Hard part 1>

**The problem** in one sentence, with the number that makes it hard.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| A | | | | |
| B | | | | |
| C | | | | |

**Choice:** "A gives us ... at the cost of ...; we accept that because ...; we would revisit
if ...". Include the arithmetic.

### 6.2 \<Hard part 2>

Same structure: problem, options table, choice with the trade-off sentence and numbers.

### 6.3 \<Hard part 3, if time>

Same structure.

## 7. Scaling and evolution

| Scale | What breaks first | Fix |
|---|---|---|
| 10x | | |
| 100x | | |

Multi-region: active-passive or active-active, what replicates how, where conflicts can occur,
and data residency. How the design ages over three years; what is cheap to change later and what
is a one-way door now.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| A stateless node dies | | | |
| The primary store fails over | | | |
| A dependency is slow, not down | | | |
| A cache cluster is lost or flushed | | | |
| A traffic spike (10x in minutes) | | | |
| A bad deploy or config push | | | |

State RPO and RTO for the data that matters, and how retries stay safe (backoff, jitter,
budgets, idempotency).

## 9. Security, privacy and abuse

- Authentication and authorization (who can read and write what).
- Abuse: spam, scraping, fraud, enumeration; the rate limits and detection you would add.
- Privacy: PII stored, encryption at rest and in transit, retention, deletion ("delete a user
  everywhere", including derived stores and backups).
- The first thing an attacker would target, and the control that stops it.

## 10. Observability and SLOs

| SLI | SLO | Alert |
|---|---|---|
| Availability of the critical call | | burn-rate alert |
| p99 latency of the critical call | | |
| Freshness or lag of the async path | | |

The dashboards you would build first, and how you would know this is broken before users tell
you.

## 11. Cost

| Line item | Arithmetic | \$/month |
|---|---|---|
| Compute | | |
| Storage | | |
| Egress / CDN | | |
| Other (managed services, GPUs, cross-AZ) | | |

The dominant cost, the main lever to reduce it, and the cost per business unit (per user, per
request, per GB served).

## 12. What great looks like: senior vs staff vs principal

| Area | Senior | Staff | Principal |
|---|---|---|---|
| Requirements | | | |
| The hard part | | | |
| Failure handling | | | |
| Cost | | | |
| Evolution and migration | | | |

Principal-only insights for this problem (3–5 bullets): the unstated constraint, the second-order
effect, the one-way door, the migration path, the org or ownership implication.

## 13. Common mistakes and red flags

The mistakes this problem invites, each with the fix (see [`README.md`](README.md) section 10 for
the general list).

## 14. Follow-up questions

Write 8–12 follow-ups an interviewer would ask, answer each out loud in under 90 seconds, then
write the short answer.

1. \<Follow-up question>
   <details><summary>Answer</summary>

   \<Short answer with the mechanism and a number.>

   </details>

2. \<Follow-up question>
   <details><summary>Answer</summary>

   \<Short answer.>

   </details>

## 15. Real-world references

How real companies built this, with the source (paper, engineering blog or talk; title,
organization, year). Only cite what you have read and can describe accurately.
