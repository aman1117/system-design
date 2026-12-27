# Design a feature-flag and dynamic configuration system (LaunchDarkly-style)

> **Asked at:** LaunchDarkly, Statsig, Optimizely, Meta, Google, Microsoft, Uber, Netflix, Atlassian, Stripe, developer-platform and infrastructure teams · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`architecture`](../architecture/), [`reliability`](../reliability/), [`networking`](../networking/), [`caching`](../caching/), [`security`](../security/), [`observability`](../observability/), [`messaging`](../messaging/), [`blob_storage`](../blob_storage/), [`api_design`](../api_design/)
> **Prerequisite reading:** [`reliability`](../reliability/) sections 13 and 14, [`architecture`](../architecture/) sections 10 and 13, [`networking`](../networking/) sections 12–14, [`observability`](../observability/) section 16, [`security`](../security/) section 16, [`../case_studies/postmortems.md`](../case_studies/postmortems.md).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A feature flag is an `if` statement whose condition lives in a database. Put that database behind a
UI and connect it to every process of every customer, and you have built a **global configuration
push system**: a click in a browser changes the behaviour of millions of processes within seconds.
That makes it the fastest way to stop an incident (a kill switch) and the fastest way to start one;
Cloudflare 2019, Fastly 2021 and CrowdStrike 2024 were all fast pushes of configuration or content.
The hard parts: evaluation must be local, deterministic and identical in a dozen SDK languages;
distribution must be fast but never *required* (the data plane must run on last-known-good state);
changes must be validated, staged, audited and reversible; and flags rot into debt. You built the
mechanisms: consistent bucketing, `evaluate()`, `validate()` and the last-known-good `FlagClient` in
[`architecture/feature_flags.hpp`](../architecture/feature_flags.hpp), wave rollouts and
`expected_blast` in [`architecture/cells.hpp`](../architecture/cells.hpp), jittered reconnects in
[`reliability/resilience.hpp`](../reliability/resilience.hpp), connection servers and reconnect storms in
[`networking/ws_fanout.hpp`](../networking/ws_fanout.hpp), the transactional outbox in
[`messaging/outbox.hpp`](../messaging/outbox.hpp), `If-Match` concurrency in
[`api_design/etag.hpp`](../api_design/etag.hpp), key rotation in [`security/tokens.hpp`](../security/tokens.hpp)
and the hash-chained audit log in [`security/audit_log.hpp`](../security/audit_log.hpp).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: SaaS or internal, server vs client SDKs, propagation SLO, experiments, approvals | You see a config-push system, not a CRUD app |
| 5–10 | Estimates: flags, payload sizes, connections, changes/s, evaluations/s, events | Data is tiny; connections and evaluations are huge |
| 10–15 | Flag model and targeting rules; management, SDK and stream APIs | A precise evaluation order and versioned environments |
| 15–25 | Control plane, change log, snapshots + CDN, stream servers, SDKs, relay, events | Control plane separated from a statically stable data plane |
| 25–45 | Deep dives: bucketing, where to evaluate, distribution and last-known-good, change safety, experiments and flag debt | Hash math, monotone rollouts, blast-radius numbers, real outages |
| 45–60 | Scale, failure modes, security, cost | Static stability, signed payloads, build vs buy |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Multi-tenant SaaS or an internal platform? | Tenant isolation, abuse, per-request cost on client-side endpoints |
| Server-side SDKs only, or browsers and mobile apps too? | Clients cannot be trusted with targeting rules and cannot hold connections in the background |
| Booleans only, or multivariate values and JSON configuration? | Payload size, validation, schema evolution |
| Propagation target? | Streaming vs polling, and what "done" means |
| What must happen when the service is unreachable? | Last-known-good and defaults: the most important requirement |
| Experiments on top of flags? | Exposure logging, assignment stability, sample-ratio checks |
| Approvals, audit, compliance? | Change workflow, immutable history |

**Functional.** (1) Flags with variations (boolean, string, number, JSON), per environment. (2)
Targeting: individual targets, rules over context attributes, segments, percentage rollouts,
prerequisites. (3) SDKs that evaluate with no network call on the request path. (4) Changes reach
SDKs within seconds; scheduled changes and progressive rollouts. (5) Audit log, approvals, RBAC,
kill switches. (6) Evaluation telemetry, exposure events for experiments, stale-flag detection.

**Non-functional.**

| Property | Target |
|---|---|
| Evaluation latency (server SDK, in process) | p99 < 10 µs per flag; zero network calls |
| Propagation, change committed → applied by streaming SDKs | p99 < 5 s for 99% of connected SDKs; polling SDKs < 60 s |
| Data-plane availability | Evaluation never fails because the service is down (static stability); SDK init p99 < 2 s |
| Control-plane availability | 99.9% for writes (a short write outage delays changes, nothing else) |
| Consistency | Per environment, SDKs apply changes in version order and never see a partial change |
| Determinism | The same context gets the same variation in every SDK, language and process |
| Durability | Every change, approval and actor kept for 7 years, tamper-evident |

**Out of scope:** experiment statistics engine (we feed it), code deployment pipelines
([`28-ci-cd-platform.md`](28-ci-cd-platform.md)), general secrets storage.

---

## 2. Back-of-the-envelope estimates

**Assumptions (SaaS):** 5,000 customer accounts, 20,000 environments, 1M flags, 3M flag-environment
configurations of ~1 KB; 2M connected server-side SDK processes; 300M client sessions/day, with
10M concurrent browser streams and 20M concurrent foreground mobile sessions polling every
15 minutes; 100,000 flag changes/day including automated rollout steps, peak 10x average.

- **Config size:** $3 \times 10^6 \times 1\ \text{KB} = 3$ GB in total. An average environment is
  150 flags ≈ 150 KB (≈ 30 KB gzipped); the largest, 10,000 flags plus segments, ≈ 15 MB.
- **Writes:** $100{,}000 / 86{,}400 = 1.2$/s, **~12/s peak**. One relational primary handles that
  with room to spare.
- **Audit:** $100{,}000 \times 4\ \text{KB} = 400$ MB/day, 146 GB/year.
- **Evaluations (on customers' CPUs):** assume 500/s per SDK process:
  $2 \times 10^6 \times 500 = 10^9$/s, about 86 trillion/day. As remote calls this would be a billion
  requests per second and a network hop inside every customer request. **Evaluation must be local.**
- **Streaming connections:** 2M + 10M = 12M. At 32 KB per connection (the
  `ConnServerSpec` assumption in [`networking`](../networking/) section 14) that is 384 GB of RAM in
  total; capping each server at 100,000 connections to bound reconnect storms gives 120 servers,
  plus N+2 in each of 3 regions = **126**. That covers server failures, **not a region loss**: the
  two survivors' 84 servers hold 8.4M of the 12M connections. Either admission control refuses the
  3.6M overflow (`503` + `Retry-After`) and those SDKs poll the CDN, so propagation for them
  degrades from ~2 s to ~30 s until the region returns (the choice here, because evaluation is
  local and a flag change can wait 30 s); or size each region to carry half the load, the
  $z/(z-1)$ = 1.5x rule of [`estimation`](../estimation/) (with $z$ = 3 regions and one lost, the other
  $z - 1$ = 2 carry everything): 3 × (60 + 2) = **186 servers**,
  +\$8,800/month, if the 5 s SLO must hold through a region loss.
- **Fan-out of one change:** the largest environment has 100,000 server SDKs and 2M browser streams:
  2.1M messages of ~1 KB within the 5 s SLO = 420,000 messages/s for a few seconds, ~3,500/s per
  server. Browser streams need re-evaluation per context at the stream server (rules stay private,
  6.2): 2M × ~5 µs = 10 CPU-seconds, spread over the fleet.
- **Reconnect storm:** if the whole stream tier restarts, 12M clients reconnect; jittered over 60 s
  that is 200,000 TLS handshakes/s, about 100–200 cores at an assumed 1,000–2,000 full handshakes
  per core-second: the tier must be sized for its own restart. With version-aware resume (6.3)
  almost none need a payload; without it,
  $2\text{M} \times 30\ \text{KB} + 10\text{M} \times 2\ \text{KB} = 80$ GB, served by a CDN.
- **Client requests:** session inits $300\text{M} / 86{,}400 = 3{,}500$/s; mobile polls
  $20\text{M} / 900\ \text{s} = 22{,}200$/s; **~25,700/s average**, ~77,000/s peak.
- **Telemetry:** evaluation summaries, one per SDK per minute: $2\text{M}/60 = 33{,}000$ req/s × 2 KB
  = 67 MB/s; experiment exposures 5B/day = 58,000/s × 300 B = 17 MB/s, ~1.5 TB/day.

**So what:**

1. **The data is tiny and the write rate is trivial**: a single-writer relational control plane is
   right; spend the design on reads, distribution and safety.
2. **Evaluations outnumber anything a service could answer by orders of magnitude**: SDKs evaluate
   locally, and the data plane must keep working with the control plane gone.
3. **Connections and reconnects, not bytes, size the streaming tier**: resume by version, cap
   connections per server, jitter reconnects.
4. **Client-side request count drives cost** (section 11), so mobile polling intervals are a
   business decision.

---

## 3. API design

**Management API** (REST, versioned, optimistic concurrency with `If-Match`,
[`api_design`](../api_design/) section 8):

```http
PATCH /api/v2/projects/web/flags/new-checkout/environments/production
If-Match: "42"
Idempotency-Key: 6d1f0b7e-3c1a-4bb2-9a55-2f1a0e9c7d11

{"comment": "Ramp to 25% in NZ and AU", "ticket": "REL-2231",
 "instructions": [{"kind": "updateRuleRollout", "ruleId": "r1", "weights": {"on": 25000, "off": 75000}}]}

200 {"version": 43, "envVersion": 18423, "status": "applied"}
202 {"changeRequestId": "cr_913", "status": "pending_approval", "approvers": ["team-checkout-leads"]}
409 {"error": "version_conflict", "currentVersion": 44}
422 {"error": "validation_failed", "details": ["weights must sum to 100000"]}
```

Semantic **instructions** ("update rule r1's rollout") are validated intent and survive concurrent
edits to other rules; positional JSON Patch does not. The response says whether the change applied
or waits for approval. A **kill switch** is `POST .../environments/production/kill`: it can only set
the flag to its off variation, needs the incident-responder role instead of an approval, and is
audited and announced.

**SDK data plane:**

```http
GET /sdk/v1/environments/{envId}/snapshot          Authorization: <server SDK key>
If-None-Match: "18390"
-> 302 to https://cdn.example.com/snap/{envId}/18423.json.gz   (immutable, signed, cacheable forever)

GET /sdk/v1/stream                                  Authorization: <server SDK key>
Accept: text/event-stream
Last-Event-ID: 18422
```

```text
event: patch
id: 18423
data: {"kind": "flag", "key": "new-checkout", "version": 43, "object": {"...": "full flag config"}}

event: put
id: 18500
data: {"snapshotUrl": "https://cdn.example.com/snap/env_7/18500.json.gz", "envVersion": 18500}

: heartbeat
```

`patch` carries one full flag object, never a diff of a diff, so applying it is idempotent. A
`put` (sent when the client's `Last-Event-ID` is older than the server's retained window) points
at a snapshot instead of inlining megabytes into the stream.

**Client-side evaluation** (browsers and mobile; the client never sees rules):

```json
POST /eval/v1/{clientSideId}
{"context": {"kind": "user", "key": "u_123", "country": "NZ", "plan": "pro"}}

{"envVersion": 18423,
 "flags": {"new-checkout": {"value": true, "variation": 1, "version": 43, "trackEvents": true},
           "banner-color": {"value": "teal", "variation": 2, "version": 7}}}
```

**Telemetry:** `POST /events/v1/bulk` with evaluation summaries (counts per flag, variation and
version per interval) and deduplicated exposure events. Rate limits per SDK key; `429` with
`Retry-After`.

---

## 4. Data model and storage choice

**Flag configuration** (one per flag per environment):

```json
{"key": "new-checkout", "version": 43, "on": true, "salt": "9f2c41",
 "variations": [false, true], "offVariation": 0,
 "prerequisites": [{"key": "payments-v2", "variation": 1}],
 "targets": [{"variation": 1, "values": ["u_qa_1", "u_qa_2"]}],
 "rules": [{"id": "r1", "clauses": [{"attribute": "country", "op": "in", "values": ["NZ", "AU"]}],
            "rollout": {"bucketBy": "key", "weights": [[1, 25000], [0, 75000]]}}],
 "fallthrough": {"variation": 0},
 "meta": {"owner": "team-checkout", "temporary": true, "expiresAt": "2027-01-31", "kind": "release"}}
```

**Tables** (relational, sharded by `account_id`; tiny):

```sql
environments(env_id PK, account_id, env_version BIGINT, approval_policy JSONB,
             sdk_key_hash, mobile_key_hash, client_side_id)
flags(account_id, project, flag_key, kind, variations JSONB, temporary BOOL, owner,
      expires_at, archived_at, PRIMARY KEY (account_id, project, flag_key))
flag_configs(env_id, flag_key, version INT, config JSONB, PRIMARY KEY (env_id, flag_key))
segments(env_id, segment_key, version INT, rules JSONB, PRIMARY KEY (env_id, segment_key))
changes(env_id, env_version, flag_key, actor, comment, before JSONB, after JSONB,
        approvals JSONB, prev_hash BYTEA, hash BYTEA, created_at,
        PRIMARY KEY (env_id, env_version))                       -- audit log and outbox in one
change_requests(id PK, env_id, flag_key, proposed JSONB, status, reviewers JSONB)
```

**The environment version is the serialization point.** Every change runs one transaction: lock the
environment row, increment `env_version`, write `flag_configs` (version + 1), insert the `changes`
row with `hash = H(prev_hash, change)`. That gives a total order per environment, a gapless sequence
SDKs can check, a tamper-evident audit chain ([`security/audit_log.hpp`](../security/audit_log.hpp)), and
a transactional outbox for publishing ([`messaging/outbox.hpp`](../messaging/outbox.hpp)). At 12
writes/s, row locks cost nothing.

**Big segments** (lists of millions of user keys, e.g. "all enterprise seats") do not fit in a
snapshot: store `(env_id, segment_key, context_key)` in a key-value store, synced to a store the
customer's SDKs can query (with a membership cache), and reference the segment by key in rules.

**Snapshots:** `snap/{env_id}/{env_version}.json.gz` in object storage, immutable, signed (section
9), behind a CDN with a 1-second-TTL `latest` pointer ([`blob_storage`](../blob_storage/) section 15).

| Access pattern | Rate | Served from |
|---|---|---|
| Evaluate a flag | 10⁹/s, all customers | SDK memory |
| SDK start: full environment | ~50/s avg, bursts at deploys | CDN snapshot |
| Change notification | ~12/s, fanned out to millions | Stream servers |
| Client-side evaluation | ~25,700/s | Edge evaluators with cached snapshots |
| Write a change | ~12/s peak | Config DB primary |
| Audit query, change history | low | Config DB replica, archive |
| Evaluation summaries, exposures | 33,000 + 58,000/s | Event ingest → Kafka → warehouse |

---

## 5. High-level design

```mermaid
flowchart LR
    UI["Dashboard, API,<br/>Terraform"] --> API["Flag API<br/>RBAC, validation,<br/>approvals"]
    API --> DB[("Config DB<br/>single writer region")]
    DB --> AUD["Audit chain<br/>7-year archive"]
    DB -->|"outbox"| LOG["Change log<br/>partitioned by env"]
    LOG --> SB["Snapshot builder<br/>render, sign, upload"]
    SB --> OBJ["Object storage<br/>immutable snapshots"]
    OBJ --> CDN["CDN<br/>snapshots, latest pointer"]
    LOG --> SS["Stream servers<br/>SSE, per region"]
    SS --> SDK["Server SDKs<br/>local evaluation,<br/>last-known-good"]
    CDN --> SDK
    SS --> RP["Relay proxy<br/>customer network"]
    RP --> SDK2["SDKs behind<br/>the relay"]
    CDN --> EDGE["Edge evaluators<br/>per-context values"]
    EDGE --> CLI["Browsers and<br/>mobile apps"]
    SDK -->|"summaries, exposures"| EV["Event ingest<br/>Kafka"]
    CLI --> EV
    EV --> AN["Analytics, experiments,<br/>flag health"]
    AN --> GR["Guarded rollout<br/>controller"]
    GR --> API
```

- **Control plane:** the Flag API validates, enforces RBAC and approval policies, and commits to a
  single-writer relational database (one region, synchronous replica in another AZ, async replicas
  elsewhere). An outbox relay publishes each committed change to a **change log** partitioned by
  environment, so changes of one environment stay ordered.
- **Snapshot builder** renders the full environment at each version, signs it, uploads it and moves
  the `latest` pointer. **Stream servers** in every region keep SSE connections, subscribe to the
  partitions of the environments they host, keep the last few thousand changes per environment for
  resume, and push patches.
- **SDKs** evaluate in process from memory, persist last-known-good, and send summaries. A **relay
  proxy** in the customer's network holds one upstream stream and serves thousands of local SDKs
  (fewer connections, and SDKs start even if the internet path is down).
- **Edge evaluators** hold snapshots in memory and evaluate a browser or mobile context in
  microseconds, returning only that context's values.
- **Guarded rollout controller** advances progressive rollouts and rolls back on metric regressions
  per variation (6.4). **Analytics** feeds experiments and flag-health (6.5).

**Critical path 1: a change reaches every SDK.**

```mermaid
sequenceDiagram
    participant E as Engineer
    participant API as Flag API
    participant DB as Config DB
    participant L as Change log
    participant SB as Snapshot builder
    participant SS as Stream server
    participant SDK as Server SDK
    E->>API: PATCH new-checkout, If-Match 42, rule r1 to 25 percent
    API->>API: authorize, validate, approval policy met
    API->>DB: txn: env version 18423, flag v43, audit row with hash
    DB-->>API: committed
    API-->>E: 200, version 43
    DB->>L: outbox relay publishes env 18423
    L->>SB: render, sign and upload snapshot 18423
    L->>SS: patch new-checkout v43, env 18423
    SS->>SDK: SSE patch, id 18423
    SDK->>SDK: 18423 equals current plus 1, swap atomically
    Note over SDK: a gap triggers a snapshot fetch instead
```

**Critical path 2: a process starts while the service is degraded.**

```mermaid
sequenceDiagram
    participant P as App process
    participant SDK as SDK
    participant F as Local file or relay
    participant CDN as CDN
    participant SS as Stream server
    P->>SDK: init with SDK key, wait at most 2 s
    SDK->>F: read last-known-good snapshot 18390
    F-->>SDK: verified snapshot 18390, ready
    SDK->>CDN: GET latest, If-None-Match 18390
    CDN-->>SDK: snapshot 18423
    SDK->>SS: open SSE, Last-Event-ID 18423
    Note over SDK,SS: stream breaks
    SDK->>SDK: keep evaluating on 18423, reconnect with jittered backoff
    SDK->>SS: reconnect, Last-Event-ID 18423
    SS-->>SDK: patches 18424 to 18426
```

---

## 6. Deep dives

### 6.1 Evaluation semantics and deterministic bucketing

**Evaluation order** (identical in every SDK, and returned as a `reason` for debugging):

```cpp
struct Answer { std::string variation, reason; };

Answer evaluate(const Flag& flag, const Context& ctx, const Store& store, int depth = 0) {
    if (!flag.on) return {flag.off_variation, "OFF"};
    for (const auto& pre : flag.prerequisites)  // no cycles: checked at write time
        if (depth > 10 || evaluate(store.at(pre.key), ctx, store, depth + 1).variation != pre.variation)
            return {flag.off_variation, "PREREQUISITE_FAILED"};
    for (const auto& t : flag.targets)
        if (t.values.contains(ctx.key)) return {t.variation, "TARGET_MATCH"};
    const auto holds = [&](const Clause& c) { return matches(c, ctx, store); };  // unknown operator: false
    for (const auto& rule : flag.rules)  // first match wins
        if (std::ranges::all_of(rule.clauses, holds)) return {pick(flag, rule.rollout, ctx), "RULE_MATCH"};
    return {pick(flag, flag.fallthrough, ctx), "FALLTHROUGH"};
}
```

`evaluate()` in [`architecture/feature_flags.hpp`](../architecture/feature_flags.hpp) has the same
shape (kill switch, rules in order, then the rollout) without prerequisites and individual targets.

**Bucketing.** A percentage rollout must give the same answer for the same context on every server,
in every language, on every request, without storing anything (‖ joins texts):

```math
b = \frac{\text{top 53 bits of } \mathrm{SHA256}(\text{salt} \,\|\, \text{"."} \,\|\, \text{unitId})}{2^{53}} \in [0, 1)
```

The salt is unique per flag (`validate()` rejects a reused one), and the context gets the first
variation whose cumulative weight (in units of 1/100,000) exceeds $b$. This is `bucket()` in
[`architecture/feature_flags.hpp`](../architecture/feature_flags.hpp) ([`architecture`](../architecture/)
section 13). Why 53 bits: an IEEE double holds 53 bits exactly, so dividing by $2^{53}$ is exact in
every language, including JavaScript, whose `Number` is an IEEE double (it also has `BigInt`,
arbitrary-precision integers, but `BigInt` cannot be mixed with `Number` arithmetic and is slower, so the protocol
avoids it). The hash input is a
**protocol**: encoding (UTF-8), separator and unit attribute are specified, and every SDK runs a
shared table of test vectors in CI. It must also be uniform: in the module, 100,000 users in 100
one-percent bins give a chi-square of 109.1, while a character-sum "hash"
scores over 3 million. (Each bin adds (users − 1,000)² ÷ 1,000. An even hash scores about 99, one less
than the number of bins, and passes 148.3 only once in 1,000 runs.) Changing the function reassigns every
user of every running rollout and
experiment.

| Assignment strategy | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| `random()` per evaluation | Coin flip on each call | Trivial | A user flips between variations on every request | Never |
| Stored assignment | Assign once, store (user, flag) → variation | Survives any rule change | A database read on the hot path; 10⁹ evaluations/s | Sticky experiments for a few flags |
| Hash of user key only | $b = H(\text{key})$ | Deterministic | The same 5% of users get every new feature first | Never |
| **Hash of (per-flag salt, unit)** | The formula above | Deterministic, stateless, independent across flags | Changing salt or weights reassigns users | **Default** |

**Monotone rollouts.** With variations ordered [on, off], a context is on iff $b \lt p$. Raising $p$
from 0.10 to 0.20 enlarges the set: everyone with $b \lt 0.10$ also has $b \lt 0.20$. So 10% of users switch,
all from off to on, and nobody who saw the feature loses it (the module's check raises 1→5→20→50→100%
and removes 0 users at every step). Three traps:

- **Putting the stage in the hash** (re-rolling at each raise): a user of the old cohort stays with
  probability $p_{\text{new}}$, so a raise removes $p_{\text{old}}(1 - p_{\text{new}})N$ users: those who
  were in before and draw "out" now.
  `feature_flags.hpp` measures 5,083 of 50,000 for 20→50% against 5,000 predicted.
- **More than two arms.** Contiguous ranges are not minimal: moving a 3-arm split from thirds to
  50/25/25 (A gains, B and C shrink) reassigns $b \in [1/3, 1/2)$ from B to A and $b \in [2/3, 3/4)$
  from C to B: 25% of users move, including 8.3% who move from C to B although both arms shrank (A
  grows by 16.7%, so 16.7% is the least possible).
  Experiments therefore fix weights for their duration.
- **Changing the salt** re-randomises: for a two-arm split at share $p$, a fraction $2p(1-p)$ of users
  changes variation: $p(1-p)$ from on to off and as many from off to on (50% of users at $p = 0.5$). Use
  it deliberately to start a fresh experiment
  iteration, never mid-rollout.

**Why a per-flag salt.** Without it, users with low hashes are in *every* small rollout and absorb
every early bug: in the module, a 10% flag B contains 100% of a 10% flag A's users. With per-flag
salts, $P(B \mid A)$, the chance to be in B for a user who is in A, is 10.23%, as independence predicts,
and the chance a user is in two given 5%
rollouts is 5% × 5% = 0.25%.

**Stability across identities.** If the unit is the user key, an anonymous visitor who logs in may
switch variation; bucket experiments on a stable id (account, device), or alias the anonymous key to
the user key. Account-level features (B2B) bucket by `account_id` so one company sees one behaviour.

**Cost.** One SHA-256 over ~60 bytes is well under a microsecond; a flag with a few rules evaluates
in 1–5 µs. A request evaluating 20 flags spends < 100 µs, and SDKs memoise per (flag, context)
within a request.

### 6.2 Where to evaluate: in process, remotely, or at the edge

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Local, server SDK** | The SDK holds every rule of the environment and evaluates in memory | Microseconds; no network dependency; works offline | Rules and segment lists live on the customer's servers; memory per payload (up to 15 MB) | **Trusted backends** |
| Remote evaluation API | Each evaluation is an RPC | Thin SDK; rules stay central | +1–50 ms and an availability dependency per call; 10⁹ req/s | Languages without an SDK, rare calls |
| Sidecar or daemon | A local process evaluates for the host | One copy per host; any language over localhost | Another process to run; still a local hop | Polyglot hosts |
| **Edge evaluation for clients** | Client sends its context once; an edge node evaluates all client flags and returns values; stream pushes re-evaluated values | Rules and other users' targeting never reach the device; one request per session | A request per session or poll; per-context responses do not cache | **Browsers and mobile** |
| Rules shipped to the client | Client-side SDK evaluates locally | No per-session request | Leaks targeting lists ("customers: acme, globex"), segment members, upcoming features | Only for non-sensitive, public rules |

**Choice:** server SDKs evaluate locally; browsers and mobile apps get per-context values from edge
evaluators (snapshot cached in edge memory, evaluated in microseconds), plus a stream (web) or
foreground polling (mobile). A relay proxy serves customers who need one egress point or run where
the internet is unreliable.

### 6.3 Distribution: streaming vs polling, versions, last-known-good and safe defaults

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Poll the origin | `GET` every $T$ | Simple | Load grows as clients ÷ $T$; staleness $T$; origin is a dependency | Small internal systems |
| **Poll a CDN** | `GET latest` with ETag; immutable snapshots | Cheap, cacheable, survives origin outages | Staleness $T$ + pointer TTL; per-request fees at scale | Fallback, mobile, restricted networks |
| **SSE stream** | One long HTTP response; server pushes patches; `Last-Event-ID` resume | Seconds of latency; plain HTTP through proxies; built-in resume | Millions of open connections; reconnect storms | **Server SDKs and browsers** |
| WebSocket | Bidirectional socket | Two-way | Nothing to send upstream; proxies and load balancers handle it worse than HTTP | Not needed |
| Push notifications | Mobile OS push wakes the app | Reaches background apps | Best effort, throttled, delayed | Nudging mobile to poll after urgent kills |

**Choice:** SSE for server SDKs and browsers ([`networking`](../networking/) section 13), CDN-hosted
immutable snapshots for initialisation, resume beyond the window and polling fallback; mobile polls
on foreground and every 15 minutes while active.

**Ordering and atomicity.** Every patch carries `envVersion`. The SDK applies $v$ only if
$v = \text{current} + 1$, swapping in a new immutable map (readers never see half a change);
duplicates ($v \le$ current) are ignored; a gap fetches the snapshot at or after $v$. Snapshots
contain the whole environment, so prerequisite flags are always consistent with each other.

**Propagation budget:**

| Stage | p99 budget |
|---|---|
| Validate and commit (single writer region) | 150 ms |
| Outbox relay to change log | 250 ms |
| Change log replicated to 3 regions | 300 ms |
| Stream servers push to their share of up to 2.1M connections | 1,000 ms |
| Network and SDK apply | 300 ms |
| **Total** | **2.0 s** against a 5 s SLO |

(Measured p99s of stages do not simply add up, see
[`33-vector-search-rag.md`](33-vector-search-rag.md) section 10. These are budgets, and the 3 s of slack
absorb the difference.)

Polling SDKs see changes within the 30 s interval plus the 1 s pointer TTL; mobile apps within
15 minutes or at the next foreground. **The slowest client sets the SLO, not the median**:
`propagation_delays()` in [`architecture/feature_flags.hpp`](../architecture/feature_flags.hpp) puts
a kill switch on 10,000 clients at p99 29.7 s by polling every 30 s, 58.6 s by push alone (the 2% whose
stream is down learn only on reconnect), and 11.6 s by push with a polling backstop, which is why
streaming SDKs also poll occasionally. **Measure it end to end:** canary SDKs in every region and
cell subscribe to a canary environment that changes every 10 s and report commit-to-apply latency.

**Reconnect storms.** A dead stream server drops 100,000 connections. Clients reconnect with full
jitter over 30 s (`reconnect_storm` in [`networking/ws_fanout.hpp`](../networking/ws_fanout.hpp) shows
lockstep vs jittered), ~3,300 handshakes/s across ~125 survivors, and resume from their
`Last-Event-ID`, receiving the few patches they missed instead of 30 KB snapshots. The 100,000-per-server
cap is a blast-radius choice: the same 12M connections on 18 servers of 700,000 would make every
server loss a 700,000-client storm.

**Last-known-good, in layers.** In-memory snapshot → local file (or the relay, or a customer-owned
Redis store) → CDN snapshot → code default. **LKG never expires**: a stale but valid configuration is
always better than code defaults, so the SDK reports its staleness as a metric instead of discarding
it. This is static stability ([`reliability`](../reliability/) section 14): the data plane keeps its
last configuration when the control plane disappears. In Google's June 2019 networking incident,
the network control plane did not persist its configuration, so when automation descheduled it in
several locations at once the configuration had to be rebuilt and redistributed over an already
congested network
([postmortem 9](../case_studies/postmortems.md#9-google-cloud-automation-descheduled-the-network-control-plane-2019-06-02)).

**Safe defaults.** The code default (`variation("new-checkout", ctx, false)`) is used only when no
configuration exists at all, so it must equal **what production does today**: the old path for a
flag in rollout, the new path for a feature that has been at 100% for months (or, better, a removed
flag). A linter compares code defaults with the served variation and flags mismatches.

**Validate before apply.** The SDK verifies the snapshot signature and schema and refuses an
implausible change (more than half of the flags disappearing, a size outside bounds), keeping LKG and
reporting it. An unknown operator or field evaluates as "no match" with reason `UNSUPPORTED`; it never
throws. The module's `run_fleet` shows the difference: through a bad push (`percent: null`), a
control-plane outage and a fleet restart, `FlagClient` (validate, keep LKG, boot from disk) serves 0
errors in 130,000 requests, while `NaiveClient` serves 19,790 errors during the bad push and 20,000
requests on compiled-in defaults after the restart. A fleet that "repairs" its configuration whenever
it looks wrong can also amplify one bad value into an outage, as Facebook's September 2010
cache-repair loop did
([postmortem 1](../case_studies/postmortems.md#1-facebook-a-cache-repair-loop-overloaded-its-own-database-2010-09-23)):
treat *unknown* as unknown, keep LKG, and refetch with jitter and a rate limit.

### 6.4 Change safety: validation, approvals, staged rollouts and kill switches

The system you are designing is the pattern behind several famous outages:

| Incident | What was pushed | Missing control | Control in this design |
|---|---|---|---|
| [Knight Capital, 2012](../case_studies/postmortems.md#3-knight-capital-a-partial-deploy-woke-up-dead-code-2012-08-01) | A repurposed flag, with one of eight servers still on old code | No flag reuse rule, no deploy verification, no kill switch | Keys never reused (archived keys are tombstoned), version skew visible, tested kill switches |
| [Cloudflare WAF, 2019](../case_studies/postmortems.md#10-cloudflare-one-waf-regex-exhausted-cpu-worldwide-2019-07-02) | A rule sent globally in seconds by the config system (Quicksilver, p99 2.29 s per Cloudflare) | Config skipped the staged rollout used for code | Staged rollouts by default; an emergency global path reserved for kills |
| [Fastly, 2021](../case_studies/postmortems.md#14-fastly-a-valid-customer-config-hit-a-latent-bug-everywhere-2021-06-08) | One customer's **valid** config that triggered a latent bug in every PoP | One tenant's config reached the whole shared fleet | Tenant isolation in edge evaluators and stream servers; cells |
| [CrowdStrike, 2024](../case_studies/postmortems.md#19-crowdstrike-a-content-update-crashed-windows-hosts-2024-07-19) | A content update to the whole fleet; 21 input fields where the interpreter expected 20 | Content treated as data, not staged; one validator, which had a bug | SDKs tolerate unknown fields; canary rings for platform payload changes; customers choose rollout timing |

**Layers of safety for a flag change:**

| Layer | Mechanism | Catches |
|---|---|---|
| Validation | Types match variations; weights sum to 100,000; prerequisite graph acyclic; JSON values match a declared schema; rules reference existing segments | Malformed changes |
| Guardrails | Changes in production that move more than X% of traffic, or more than N flags at once, need approval; change freezes | Fat fingers, runaway scripts |
| Approvals | Per-environment policy (one or two reviewers, not the author); change requests like pull requests; scheduled changes | Unreviewed risk |
| **Progressive rollout** | 1% → 5% → 25% → 100% with bake times, per-variation metrics compared, automatic rollback on regression | Bad behaviour that monitoring sees |
| Platform cells | Stream servers, edge evaluators and the snapshot format roll out cell by cell ([`architecture`](../architecture/) section 10) | The platform's own bugs |
| SDK defence | Signature, schema, implausible-change refusal, unknown-means-no-match | Bad payloads that passed everything else |

**Blast radius, computed.** Using the closed form of [`architecture`](../architecture/) section 10
(`expected_blast` in [`architecture/cells.hpp`](../architecture/cells.hpp)): incremental wave weights
$w = (0.01, 0.04, 0.20, 0.75)$ at minutes $a = (0, 10, 30, 60)$, and a regression detected after an
exponential time with mean $D$. A wave goes out only if nobody has noticed by its start $a_i$, which has
probability $e^{-a_i/D}$ (37% after one $D$, 14% after two). So the expected share of users exposed is
$\sum_i w_i e^{-a_i/D}$, the weights times those chances:

- $D = 5$ min (a crash or error spike that per-variation metrics catch quickly):
  $0.01 + 0.04e^{-2} + 0.2e^{-6} + 0.75e^{-12} = 0.0159$, **1.6%** of users, versus 100% all at once.
- $D = 60$ min (a subtle regression): $0.01 + 0.04e^{-1/6} + 0.2e^{-1/2} + 0.75e^{-1} = 0.441$, **44%**.

Staged rollouts only help while bake time exceeds time-to-detect, so the investment that pays is
detection: SDK telemetry tagged with flag variation, so error rate and latency are compared between
users on and off the change (a built-in A/B guardrail), not fleet averages.

**$D$ is not a constant: it depends on the wave's size.** A guardrail can only fire once the
exposed arm has enough requests to tell the regression from noise, and a 1% wave collects them
slowly. With the control arm (99% of traffic) known precisely, the exposed arm needs about
$n \approx (1.96 + 0.84)^2 p_1(1-p_1) / (p_1 - p_0)^2$ requests to see a rise from $p_0$ to $p_1$ with 5%
false alarms and 80% power ([`30-experimentation-platform.md`](30-experimentation-platform.md) section 2
explains the two numbers; their sum squared is 7.85). This shortcut is a little pessimistic: the exact
formula needs 9,900 requests in the first row. For a service at 10,000 req/s with a 0.1% baseline error
rate:

| Regression ($p_0 \to p_1$) | Requests needed in the exposed arm | Time at 1% (100 req/s) | at 5% | at 25% |
|---|---|---|---|---|
| Crash-like, 2x (0.1% → 0.2%) | 15,700 | 2.6 min | 0.5 min | 0.1 min |
| 1.5x (0.1% → 0.15%) | 47,000 | 7.8 min | 1.6 min | 0.3 min |
| Subtle, 1.2x (0.1% → 0.12%) | 235,000 | 39 min | 7.8 min | 1.6 min |

So the $D$ = 5 min case holds for crash-like regressions on a busy service, and a subtle one is
invisible during a 10-minute 1% bake. Set each wave's **minimum sample**, not a clock: bake until
the exposed arm has $n_{\min}$ requests (and at least one daily-traffic cycle for slow-burn
effects), with $n_{\min}$ chosen from the smallest regression you must catch, and evaluate it
with a sequential test so that checking every minute does not inflate false alarms (the peeking
problem of [`observability`](../observability/) section 16). A low-traffic service may need a
larger first wave, or a longer one, to see anything at all.

**Kill switches.** A kill switch is a flag whose off variation is the known-good path.

- **Fast path that can only go back**: `kill` sets the off variation, skips approvals and waves,
  and is audited and announced. It is safe to be fast because it moves toward known-good state.
- **Tested**: the off path is code that may not have run for months. Exercise it in staging and in
  game days; otherwise turning it off is an untested deploy (Knight Capital's dead code).
- **Independent of the platform**: if streaming is down, a kill cannot propagate by streaming.
  SDKs fall back to polling the CDN, and they honour a local operator override (file or environment
  variable) so a customer can kill a feature with no dependency on you.
- **Pre-created** for risky dependencies (new payment provider, new cache tier), with runbooks
  naming them.

### 6.5 Experimentation integration and flag debt

**Exposure events.** When a flag in an experiment is evaluated, the SDK emits
`{context_key, flag, variation, flag_version, ts}`, deduplicated per (context, flag, variation)
in a bounded LRU for an hour. The warehouse joins first exposure with later metric events per
context: only exposed users count, which is what makes small features measurable.

**Rules that keep results trustworthy:**

- **Sample ratio mismatch (SRM) check** on every experiment: 1M exposed users at 50/50 should split
  500,000 ± 500 (one standard deviation, $\sqrt{10^6 \times 0.25}$); a 505,000/495,000 split is
  5,000 ÷ 500 = 10 standard deviations away, so the assignment or logging is broken (bots filtered in one
  arm, a crash
  before exposure is logged) and the results are invalid, whatever they say.
- **Fixed weights and salt** for the duration (6.1); ramping allocation mid-experiment mixes users
  exposed for different lengths of time, and the pooled comparison can mislead (Simpson's paradox). Say B
  gets 10% of users on Friday and 50% on Sunday, and wins on both days, 10.5% vs 10% and 5.5% vs 5%.
  Pooled, B shows 6.3% and A 8.2%, only because most of B's users came on the weak day.
- **Layers for concurrency**: experiments on the same surface share a layer and get disjoint bucket
  ranges of that layer's salt (mutually exclusive); different layers hash independently and overlap
  orthogonally, Google's overlapping-experiment design.
- **The flag system assigns and logs; it does not compute statistics.** Keep the stats engine in
  the warehouse ([`observability`](../observability/) section 16 for SRM gates, CUPED and peeking;
  [`30-experimentation-platform.md`](30-experimentation-platform.md) for the platform).

**Flag debt.** A 1,000-engineer organisation creating 2 flags per engineer per month adds 24,000
flags a year; if 20% are never removed, 4,800 dead branches a year. Ten independent boolean flags on
one code path are $2^{10} = 1{,}024$ configurations nobody tests.

| Signal | Meaning | Action |
|---|---|---|
| One variation served to 100% for 30 days (from evaluation summaries) | Rollout finished | Ask the owner to remove; update the code default meanwhile |
| Zero evaluations for 7 days | Dead in code, alive in config | Archive |
| Key not found by the code-reference scanner in any repository | Same | Archive |
| Past `expiresAt` on a temporary flag | Forgotten | Escalate to the team; count against its flag budget |

Removal is a code change: generate the pull request automatically (delete the flag check and the
dead branch, Uber's Piranha approach), and **never reuse an archived key**.

---

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x connections (120M) | Stream tier size, reconnect storms | Relay proxies and a two-level fan-out (regional hubs → edge stream servers); more cells; longer heartbeats |
| 10x flags per environment (150 MB payloads) | SDK memory, init time, snapshot fetch | Per-project scoping of SDK keys, delta snapshots from a known version, lazy loading of big segments |
| 10x change rate (automation) | Patch storms to large environments | Coalesce patches per environment per 100 ms; rate-limit automated changes per environment |
| Multi-region | Control-plane writes from far regions | Keep one writer region (writes are tiny); failover in minutes is acceptable because the data plane is static; stream servers, CDN and edge evaluators in every region |
| Internal config (not flags) | Large JSON configs, schema changes | Typed schemas, config-as-code reviews and tests, the same staged pipeline: dynamic config is flags with bigger payloads |

**Evolution path.** v1: boolean flags, server SDKs, polling a CDN. v2: SSE with resume, LKG
persistence, targeting rules, audit chain, approvals. v3: progressive rollouts with guardrails, edge
evaluation for clients, experiments, stale-flag automation, relay proxy, cells.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Config DB primary down | Write errors | Promote the synchronous replica; writes paused meanwhile | Changes delayed minutes; evaluation unaffected |
| Change log or outbox relay stalled | Canary propagation lag | Snapshots still served; SDKs poll the CDN | Propagation slows to the poll interval |
| Stream server dies | Connection drops | Jittered reconnect, resume by `Last-Event-ID` | None |
| Whole stream tier down | Canary SDKs | SDKs keep LKG and poll the CDN | Changes take 30 s instead of 2 s |
| Region loss (stream tier sized N+2, not by the $z/(z-1)$ rule) | Region health, connection drops | 4M clients reconnect to the other two regions (84 servers × 100k = 8.4M cap); admission control sheds the 3.6M overflow with `Retry-After` and they poll the CDN (3.6M × 1/30 s ≈ 120k req/s, CDN-cacheable) | ~30% of SDKs see 30 s propagation instead of 2 s; evaluation unaffected |
| CDN down | Synthetic fetches | Second CDN; origin fallback with rate limits | New processes start from local LKG |
| Everything down, process restarts | n/a | Local file or relay LKG; code defaults last | Code defaults only for brand-new hosts with no LKG |
| Bad flag change | Per-variation guardrail metrics | Automatic rollback; kill switch | Bounded by wave weights (1.6% at $D$ = 5 min) |
| Bad snapshot from a platform bug | SDK refuses implausible change; canary cell first | Keep LKG; roll back the builder | None outside the canary cell |
| Gap or duplicate in patches | Version check | Snapshot refetch; ignore duplicates | None |
| Clock skew on scheduled changes | Scheduler uses the DB clock | Changes keyed on server time only | None |

---

## 9. Security, privacy and abuse

- **Keys:** server SDK keys are secrets (they download every rule); client-side ids and mobile keys
  are public and can only fetch evaluated values. Keys rotate with an overlap window during which
  both are accepted ([`security/tokens.hpp`](../security/tokens.hpp)), and scanners for leaked keys
  revoke on discovery.
- **Signed snapshots:** the snapshot builder signs each snapshot; SDKs verify with a pinned public
  key, so a compromised CDN, relay or proxy cannot inject flags.
- **RBAC and approvals** per project and environment; SSO; production changes and kill switches by
  role; a hash-chained, append-only audit of every change, approval and API token use
  ([`security`](../security/) section 16).
- **Targeting data is personal data:** contexts carry ids, emails, countries. Mark attributes private
  so they are used for evaluation and never stored in events; prefer opaque ids to emails in
  targeting lists; client-side evaluation keeps other users' targeting off devices.
- **Flags are not authorization.** A client-side flag hides a button; the server must still check
  entitlement. A flag whose value grants access must be evaluated server-side only.
- **Abuse:** per-key rate limits on evaluation and event endpoints, payload limits per environment,
  tenant id in every cache key so one tenant's snapshot can never be served to another.

---

## 10. Observability and SLOs

| SLI | SLO | How it is measured |
|---|---|---|
| Propagation, commit → applied | p99 < 5 s for streaming SDKs | Canary SDKs per region and cell on a canary environment changing every 10 s |
| SDK initialisation | 99.9% ready within 2 s (from LKG or network) | SDK telemetry |
| Edge evaluation latency | p99 < 50 ms at the edge | Edge histograms |
| Evaluation errors | < 0.01% of evaluations with reason `ERROR` or `UNSUPPORTED` | Summary events |
| LKG staleness | 99% of SDKs within 1 minute of the latest version | SDKs report their `envVersion` |
| Control-plane writes | 99.9% success | API metrics |

Dashboards: connections per stream server and cell, reconnect rate, resume vs snapshot ratio,
patches/s per environment, snapshot build latency, CDN hit ratio, approvals pending, guardrail
rollbacks, flags by lifecycle state per team.

---

## 11. Cost

Assumed list prices (approximate): 4 vCPU / 16 GB instance \$0.20/hour (\$146/month), 8 vCPU
\$0.40/hour (\$292/month); edge request plus compute \$1 per million; egress \$0.05/GB; storage-dense
Kafka broker \$1,000/month; object storage \$0.023/GB-month.

| Item | Arithmetic | Monthly |
|---|---|---|
| Stream servers | 126 × \$146 | \$18,400 |
| Client evaluation requests | 25,700/s × 2.63M s = 67,600M × \$1/M | \$67,600 |
| Egress | ~3.5 TB/day (heartbeats ~1.7, polls ~1.0, client inits ~0.6, snapshots and patches ~0.2) × 30.4 × \$50/TB | \$5,300 |
| Telemetry pipeline | 20 ingest + 20 aggregation nodes × \$292, 12 Kafka brokers × \$1,000, 135 TB of exposures × \$23, warehouse queries ~\$10,000 | \$37,000 |
| Control plane (API, DB, builders, approvals, audit) | | \$10,000 |
| **Total** | | **≈ \$138,000** |

Heartbeats: 12M connections × one 50-byte comment every 30 s = 20 MB/s = 1.7 TB/day. **Main lever:
client-side requests**, half the bill: polling mobile apps every 30 minutes instead of 15 saves ~\$29,000,
and evaluating only on foreground saves more; doubling the heartbeat interval halves the largest
egress line. For an **internal** platform (200,000 server processes, no client SDKs), the
infrastructure is a few stream servers, a database and a CDN, under \$10,000/month; the cost is the
team and the safety tooling, which is the real build-vs-buy question.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope and requirements | Flags in a DB, an API to read them | Server vs client SDKs, propagation SLO, experiments, approvals | Frames it as a global config-push system whose top risk is itself; defines what happens with the service gone |
| Data and storage | Flags table, cache | Versioned environments, outbox, immutable signed snapshots, audit chain | Bucketing function and payload schema as long-lived protocols with test vectors and compatibility rules |
| Scaling | Cache flags in Redis | Local evaluation, SSE + CDN, resume by version, relay proxy | Connection blast radius, reconnect math, edge evaluation to keep rules private |
| Failure handling | Default values | LKG in layers, static stability, gap detection | Kill switches independent of the platform; SDKs refusing implausible payloads; incidents mapped to controls |
| Cost and operability | Not discussed | Servers and CDN | Client request economics, guardrail rollbacks, flag debt as a measured, owned budget |
| Evolution | More flag types | Progressive rollouts, experiments | One pipeline for flags, dynamic config and content; platform rollouts by cell; build vs buy by team cost |

**Principal-only insights:**

- **This is the most dangerous deploy pipeline in the company.** Every safety rule for code
  (validation, canaries, waves, rollback) applies to flag and config changes, which is the shared
  lesson of Cloudflare 2019, Fastly 2021 and CrowdStrike 2024. The exception is the kill switch: fast
  because it can only move toward known-good state.
- **Spend availability on the data plane, not the control plane.** Evaluation must survive the
  service being gone indefinitely (LKG never expires); the write path can be one region at 99.9%.
  Saying "the control plane may be down for an hour and no customer notices" is the senior-to-principal
  jump.
- **Bucketing and payload formats are protocols forever.** Changing the hash reassigns every user and
  invalidates running experiments; adding a rule operator breaks old SDKs unless unknown means "no
  match". Version them, test them across SDKs, and roll them out by SDK version and cell.
- **Detection beats staging.** With a 60-minute time-to-detect, four waves still expose 44% of users;
  per-variation guardrail metrics that detect in 5 minutes cut it to 1.6%. Build detection first.
- **Flags are debt with interest.** $2^n$ untested configurations, Knight Capital's reused flag, and
  defaults that drift from production. Make ownership, expiry and automated removal part of the
  product, with a flag budget per team.

---

## 13. Common mistakes and red flags

- A remote call to the flag service on every request, or "cache flags in Redis" as the design.
- No answer to "the flag service is down and a new pod starts".
- `random()` for percentage rollouts; one hash for all flags; changing weights or salt mid-experiment.
- Code defaults that turn the new feature on, or drift from production.
- Shipping full targeting rules to browsers.
- Global, instant, unreviewed changes in production; no audit; no automatic rollback.
- A kill switch that has never been exercised, or that depends on the platform being up.
- Patches without versions (out-of-order application, torn reads across prerequisites).
- Reusing flag keys; no lifecycle; thousands of stale flags.
- Using flags as authorization.

---

## 14. Follow-up questions

1. **Why not call the flag service on every request?**

   <details><summary>Answer</summary>

   Volume and dependency. At ~10⁹ evaluations/s across customers it would be the largest service on
   earth for no reason, and it would add a network hop and an availability dependency to every
   request of every customer. Server SDKs evaluate in microseconds from an in-memory copy kept fresh
   by streaming; remote evaluation is only for clients that must not see rules (edge-evaluated, once
   per session) or languages without an SDK.

   </details>

2. **How does a user get the same variation on every server, in every language?**

   <details><summary>Answer</summary>

   Deterministic hashing: $b$ = top 53 bits of SHA-256 of (per-flag salt, ".", unit id) $/ 2^{53}$,
   compared with cumulative weights. Encoding and separator are specified, 53 bits make the division
   exact in every language, and every SDK runs a shared test-vector suite in CI. Nothing is stored, so
   it works with no network and no state.

   </details>

3. **You raise a rollout from 10% to 20%. Who changes variation? Can anyone lose the feature?**

   <details><summary>Answer</summary>

   With [on, off] ordering, on iff $b \lt p$, and whoever has $b \lt 0.10$ also has $b \lt 0.20$: 10% of
   users move from off to on, nobody moves back. Re-hashing per stage would instead remove
   $p_{\text{old}}(1 - p_{\text{new}})$ of users at each raise. With three or more arms, contiguous
   ranges reshuffle more users than needed (thirds to 50/25/25 moves 25%), and changing the salt moves
   $2p(1-p)$ of users, so both are forbidden during experiments.

   </details>

4. **The flag service is down for an hour. What happens to customers?**

   <details><summary>Answer</summary>

   Running processes keep evaluating on their in-memory snapshot. New processes load last-known-good
   from a local file, the relay proxy or the CDN; only a brand-new host with none of those uses code
   defaults, which by policy equal today's production behaviour. Changes queue in the control plane
   and propagate on recovery. SDKs report staleness instead of discarding LKG.

   </details>

5. **How do you guarantee SDKs never apply changes out of order or see half a change?**

   <details><summary>Answer</summary>

   One transaction per change increments a per-environment version; the outbox publishes changes in
   that order on a log partitioned by environment; each patch carries its version; the SDK applies
   only current + 1, swapping an immutable map, ignores duplicates, and refetches a full snapshot on a
   gap. Prerequisite flags come from the same snapshot, so they are always consistent.

   </details>

6. **How fast can a change propagate, and how do you know?**

   <details><summary>Answer</summary>

   About 2 s p99 by budget (commit 150 ms, outbox 250 ms, cross-region log 300 ms, fan-out 1 s, apply
   300 ms) against a 5 s SLO; polling SDKs within the 30 s interval. Know it by measuring: canary SDKs
   in every region and cell subscribe to a canary environment that changes every 10 s and report
   commit-to-apply latency as the SLI.

   </details>

7. **A customer turned a flag on and checkout broke worldwide within 10 seconds. What should have
   limited it?**

   <details><summary>Answer</summary>

   Production changes default to progressive rollouts (1%, 5%, 25%, 100% with bake times) with
   per-variation guardrail metrics that roll back automatically; changes moving more than X% of
   traffic require approval; and the kill switch returns everyone to the known-good path in seconds.
   With a 5-minute time-to-detect the expected exposure is 1.6% of users instead of 100%.

   </details>

8. **Design a kill switch.**

   <details><summary>Answer</summary>

   A pre-created flag whose off variation is the old, known-good path; a `kill` action that can only
   set off, skips approvals and waves, and is audited and announced; the off path exercised in game
   days; propagation that survives the platform being degraded (CDN polling fallback) plus a local
   operator override the customer controls; and a runbook naming the switch.

   </details>

9. **How do you integrate flags with A/B tests without biasing results?**

   <details><summary>Answer</summary>

   Log deduplicated exposure events at evaluation time and analyse only exposed users; keep weights
   and salt fixed for the experiment; run a sample-ratio-mismatch check (a 505,000/495,000 split of
   1M at 50/50 is 10 standard deviations: invalid); use layers so concurrent experiments on one surface
   are mutually exclusive. Statistics live in the warehouse, not the flag service.

   </details>

10. **How do you get rid of stale flags?**

    <details><summary>Answer</summary>

    Every temporary flag has an owner and expiry. Evaluation summaries show flags serving one variation
    to 100% for 30 days or not evaluated for 7 days; a code-reference scanner shows keys absent from
    code. Generate removal pull requests automatically, count open flags against a per-team budget,
    escalate expired ones, and tombstone archived keys so they are never reused.

    </details>

### Variants to practice

1. **A mobile app must start correctly on first launch with no network, and users stay offline for
   days.**

   <details><summary>What changes</summary>

   The last-known-good chain of 6.3 has no network layer at first launch, so the decision that flips
   is where the first configuration comes from: a signed snapshot of the client flags is **bundled
   into the app binary** at build time (200 client flags of evaluated values is a few KB) and becomes
   the initial LKG, so code defaults are never the first answer. Values are fetched at launch and
   foreground and persisted for offline starts. Propagation is now measured in days (next
   foreground) and release adoption in weeks, so kill switches target by app version and build
   number, and anything that must be killable within minutes needs a server-side switch instead of a
   client flag. The payload must stay readable by app versions years old: unknown fields ignored,
   unknown operators "no match" ([`api_design`](../api_design/) section 9 on compatible evolution).

   </details>

2. **The same system must push infrastructure configuration: 50 MB routing and rate-limit tables to
   500,000 servers with p99 propagation under 1 second.**

   <details><summary>What changes</summary>

   Full snapshots no longer fit the budget: $500{,}000 \times 50$ MB = 25 TB per change. The decision
   that flips is distribution by snapshot: send **deltas** keyed by version over a fan-out tree
   (regional hubs → rack-level proxies → hosts), falling back to content-addressed chunks of the
   snapshot when a host is too far behind ([`blob_storage`](../blob_storage/) section 8 on content
   addressing). Validation becomes stronger than for flags: configs are code with schemas and tests,
   canaried on a cell of hosts that must stay healthy before the next wave, and hosts keep the previous
   version loaded so rollback is a pointer flip. This is the shape of Facebook's Configerator and of
   the "config is code" rule in [`reliability`](../reliability/) section 13.

   </details>

3. **A bank requires two approvals for every production change, a 7-year immutable audit trail, and
   runs its services in an air-gapped network.**

   <details><summary>What changes</summary>

   The change workflow becomes the product: approval policies require two reviewers who are not the
   author, and the audit chain of section 4 is anchored externally (periodic signed checkpoints of the
   hash chain, the transparency-log idea of [`security`](../security/) section 16) and archived in
   write-once storage for 7 years; at 400 MB/day for all customers (section 2) that is about 1 TB,
   so retention costs nothing and integrity is the whole problem. Distribution flips from streaming
   over the internet to a **relay proxy inside the air gap** that imports signed snapshots through
   the bank's transfer process; SDKs verify signatures against a pinned key, and propagation becomes
   "as fast as the import", so the bank's own kill switches must be operator overrides inside its
   network.

   </details>

4. **10,000 experiments run at once on the same product, and teams keep stepping on each other.**

   <details><summary>What changes</summary>

   Independent per-flag salts (6.1) make experiments statistically independent but let them interact:
   two button-colour tests on one page produce combinations nobody designed. The decision that flips
   is the unit of randomisation: experiments are placed in **layers** (one per surface), each layer
   hashes users into 10,000 buckets with its own salt (a layer salt in place of the flag salt in
   `bucket()` of [`architecture/feature_flags.hpp`](../architecture/feature_flags.hpp)), experiments in
   a layer get disjoint bucket ranges, and layers are orthogonal, the Google overlapping-experiment
   design. The new bottleneck is traffic: a layer with 10,000 buckets and 50 experiments gives each
   at most 2% of users, so sample sizes and the SRM check per experiment become a scheduling problem,
   and exposure volume (section 2, 1.5 TB/day) grows with experiment count.

   </details>

---

## 15. Real-world references

- **Pete Hodgson, "Feature Toggles (aka Feature Flags)"**, martinfowler.com, 2017: release,
  experiment, ops and permission toggles, and why their lifetimes and dynamism differ.
- **Facebook:** Tang et al., "Holistic Configuration Management at Facebook", SOSP 2015:
  Configerator (config as code with review, automated tests and canaries), Gatekeeper (runtime
  feature gating with targeting rules), PackageVessel and MobileConfig; configuration changes as a
  leading source of incidents and the reason for treating config like code.
- **Google:** Tang, Agarwal, O'Brien and Meyer, "Overlapping Experiment Infrastructure: More, Better,
  Faster Experimentation", KDD 2010: layers, domains and hash-based assignment.
- **Kohavi, Tang and Xu, "Trustworthy Online Controlled Experiments"**, Cambridge University Press,
  2020: sample ratio mismatch, ramping pitfalls and guardrail metrics.
- **LaunchDarkly** documentation: server-side SDKs evaluate locally from rules streamed over
  server-sent events, a Relay Proxy for local fan-out and offline use, and percentage rollouts
  assigned by hashing the flag key, a salt and the context key.
- **OpenFeature** (CNCF): a vendor-neutral flag evaluation API and SDK specification.
- **Uber:** "Piranha: Reducing Feature Flag Debt at Uber" (2020): automated refactoring that removes
  stale flags and their dead branches.
- **Netflix Archaius:** open-source dynamic configuration properties library for the JVM.
- **Server-sent events:** WHATWG HTML Standard (`EventSource`, `Last-Event-ID` resume).
- **Postmortems** in [`../case_studies/postmortems.md`](../case_studies/postmortems.md):
  [Facebook 2010](../case_studies/postmortems.md#1-facebook-a-cache-repair-loop-overloaded-its-own-database-2010-09-23),
  [Knight Capital 2012](../case_studies/postmortems.md#3-knight-capital-a-partial-deploy-woke-up-dead-code-2012-08-01),
  [Google Cloud 2019](../case_studies/postmortems.md#9-google-cloud-automation-descheduled-the-network-control-plane-2019-06-02),
  [Cloudflare 2019](../case_studies/postmortems.md#10-cloudflare-one-waf-regex-exhausted-cpu-worldwide-2019-07-02),
  [Fastly 2021](../case_studies/postmortems.md#14-fastly-a-valid-customer-config-hit-a-latent-bug-everywhere-2021-06-08),
  [CrowdStrike 2024](../case_studies/postmortems.md#19-crowdstrike-a-content-update-crashed-windows-hosts-2024-07-19).
- **Google Cloud incident, 12 June 2025** (Google Cloud incident report): a new Service Control code
  path without feature-flag protection crashed on policy data with blank fields that had replicated
  globally within seconds; recovery in the largest region was slowed by a restart herd on the
  backing database without randomized backoff.
- **Google SRE book** (O'Reilly, 2016): the estimate, cited in [`reliability`](../reliability/)
  section 13, that roughly 70% of outages are due to changes in a live system.
