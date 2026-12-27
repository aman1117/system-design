# Design a distributed rate limiter

> **Asked at:** Stripe, Amazon, Google, Microsoft, Cloudflare-style edge companies, Uber, and AI labs (per-tenant token limits); a staple for API platform and infrastructure roles · **Difficulty:** ★★☆ · **Time:** 45–60 min
> **Concepts:** [`reliability`](../reliability/), [`caching`](../caching/), [`consensus`](../consensus/), [`partitioning`](../partitioning/), [`replication`](../replication/), [`api_design`](../api_design/), [`estimation`](../estimation/), [`observability`](../observability/)
> **Prerequisite reading:** [`reliability/`](../reliability/) sections 6 (load shedding), 8 (algorithms) and 9 (distributed limiting); [`caching/`](../caching/) section 11 (hot keys)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

The algorithm is the easy third of this problem, and [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)
already proves seven of them correct. The hard two thirds: counting one key's requests that
arrive at dozens of gateways in several regions without a synchronous hop you can't afford,
staying up when the counter store doesn't, and making rejection so cheap that an attacker
cannot hurt you by being rejected.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: what is limited, by which key, where, how exact, what happens on failure | You separate quotas, rate limits, concurrency limits and overload protection |
| 5–10 | Estimates: decisions/s, state size, added latency, Redis shards | State is tiny; ops/s and round trips are the constraint |
| 10–15 | API: the check RPC, 429 + headers, the rules API | Clients are told when to come back; rules are data, not code |
| 15–25 | High-level design: edge, gateways, counter store, config push | Layered limits; rejection as early as possible |
| 25–45 | Deep dives: algorithm per rule, where to count, hot keys, failure modes, multi-region | Exactness vs round trips with numbers; fail open vs closed per rule |
| 45–55 | Scaling, observability, cost, rollout | Shadow mode, config safety, build vs buy |
| 55–60 | Wrap-up | Rate limits are not capacity protection |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| What are we protecting: fairness between customers, a fragile backend, abuse (login brute force), or a commercial quota? | Each wants a different algorithm, accuracy and failure mode |
| Keyed by what: API key, user, tenant, IP/subnet, route, cost (tokens, GraphQL points)? | Keys decide state size and hot-key risk |
| Where: client SDK, edge, API gateway, sidecar, inside the service? | Earlier is cheaper; later knows more (user, cost) |
| How exact? Is 10% over the limit for one second acceptable? | Exactness costs a synchronous round trip per request |
| Local per region or global across regions? | Global exactness costs a cross-region RTT (70–150 ms) |
| Fail open or fail closed if the limiter is unavailable? | Decides whether the limiter can take the API down |
| How fast must rule changes apply? | Config push design |

**Functional requirements.** Rules match requests (route, method, tenant tier) and extract keys;
each rule has an algorithm, rate, burst or window, scope (local, region, global), mode (enforce or
shadow) and failure mode; per-customer overrides; 429 responses with `Retry-After` and limit
headers; long-window quotas (per day/month); concurrency limits for long requests; usage metrics
per key and rule.

**Non-functional requirements.**

| Property | Target |
|---|---|
| Added latency | p50 < 0.5 ms, p99 < 2 ms on the allow path (half of the requests, and 99 of 100, are faster than this); ~0 on the cached-deny path |
| Availability | The API's availability must not drop because of the limiter: 99.999% effective, by failing over to local limits |
| Accuracy | High-volume keys: in any 1 s window, admit at most 1.1x what the published policy allows ($b + r \cdot 1$ s for a token bucket: $b$ = burst size in requests, $r$ = requests refilled per second); security limits (logins, OTPs): exact |
| Throughput | 350,000 legitimate requests/s at peak, plus 10x that in rejected abusive traffic, decided locally (deny cache, leases, valid-key Bloom filter: section 6.3) |
| Rule propagation | < 10 s to every gateway; shadow mode before enforcement |

**Out of scope:** DDoS mitigation at L3/L4 (handled by the network edge), billing, WAF signatures.

## 2. Back-of-the-envelope estimates

Assumptions: **10 B API requests/day**, 3 regions, peak 3x average, **2 rule checks per request**
(one per-key group, one per-IP), 10 M active API keys, ~5 M distinct IPs active in any minute.

- **Global request rate:** a day has 86,400 s: $10^{10} / 86{,}400 = 115{,}741$/s average, x3 =
  **350,000/s peak**.
- **Per region:** each region is sized to take **half** the global peak so it can absorb a failed region: **175,000/s**.
- **Remote checks per region:** with all rules of one key co-located (section 4), 2 Lua calls per request: $175{,}000 \times 2 = 350{,}000$ calls/s.
- **Counter-store shards:** assume a Redis primary runs a short GCRA script ~80,000 times/s (one
  command thread, so ~12 µs per script); kept at most 70% busy, that is 56,000/s:
  $350{,}000 / 56{,}000 = 6.25$ → **7 primaries + 7 replicas = 14 nodes per region**, 42 in total.
- **State:** a GCRA entry is one 8-byte timestamp; with key name and Redis overhead ~100 B. Keys: $10^7 \times 2$ rule groups $\times 100\ \text{B} = 2$ GB; IPs: $5 \times 10^6 \times 100\ \text{B} = 0.5$ GB. Entries expire when the bucket refills, so idle keys cost nothing. **~3 GB per region.**
- **Latency:** in-zone RTT 0.2–0.5 ms plus ~12 µs of Lua: ~0.5 ms p50, 1–2 ms p99. Queueing is a
  small part of it: at 70% busy the 12 µs become $12 / (1 - 0.7) = 40$ µs on average and
  $\ln 100 = 4.6$ times that, ~0.2 ms, at p99; the rest is network jitter
  ([`estimation/`](../estimation/) sections 5–7).
- **Gateways** (`servers_needed` in [`estimation/estimate.hpp`](../estimation/estimate.hpp)): 20,000
  req/s each at 70% is 14,000/s: $\lceil 175{,}000/14{,}000 \rceil = 13$ (rounded up); to survive 1
  of 3 zones, any two must hold 13, so 7 per zone: $3 \times \lceil 13/2 \rceil = 21$; two spares
  (N+2) = **23 per region**.
- **Abusive traffic:** an attack at 10x legitimate load is 1.75 M req/s per region. If every rejected request cost a remote call, the counter store would need 10x the shards. **Rejections must be decided locally.**
- **Rules:** 100,000 per-customer overrides x ~500 B = 50 MB of config, pushed to every gateway.

**So what.** Memory is irrelevant (3 GB); **round trips and ops/s are the constraint**. A central
store per region is affordable for legitimate traffic, not for abusive traffic, and one abusive
key at 200,000 req/s would exceed a whole shard (80,000/s) by itself: hot keys and cheap denials
are the core of the design, not the algorithm.

## 3. API design

**Data plane.** Gateways call the limiter in-process (a library with a local cache) which talks to
the regional counter store; services that cannot embed it use a sidecar RPC modelled on Envoy's
rate limit service:

```protobuf
service RateLimiter {
  rpc Check(CheckRequest) returns (CheckResponse);
}
message CheckRequest {
  string domain = 1;                      // "public-api"
  repeated Descriptor descriptors = 2;    // [{api_key: "k_123", route: "POST /v1/charges"}, {ip_prefix: "203.0.113.0/24"}]
  uint32 cost = 3;                        // 1 by default; tokens for LLM APIs, points for GraphQL
}
message CheckResponse {
  bool allowed = 1;
  repeated RuleStatus statuses = 2;       // per rule: rule_id, limit, remaining, reset_after_ms, mode
  uint32 retry_after_ms = 3;              // max over denying rules
}
```

**To the client:** a 429 that tells it exactly when to come back. Without `Retry-After`, clients
retry immediately and turn a limit into a retry storm (the metastable loop in
[`reliability/metastable.hpp`](../reliability/metastable.hpp)).

```http
HTTP/1.1 429 Too Many Requests
Retry-After: 2
X-RateLimit-Limit: 100
X-RateLimit-Remaining: 0
X-RateLimit-Reset: 1763470325
Content-Type: application/problem+json

{"type": "https://api.example.com/errors/rate_limited", "status": 429,
 "title": "Too many requests", "rule": "per-key-writes", "retry_after_ms": 1840}
```

Successful responses carry the same `X-RateLimit-*` headers so well-behaved clients slow down
before hitting the wall. (The IETF httpapi working group is standardizing `RateLimit` header
fields; the draft's names changed between versions, so many APIs still use `X-RateLimit-*`.)

**Control plane: rules are data, versioned and reviewable.**

```http
PUT /v1/rules/per-key-writes
If-Match: "v41"

{"match": {"route_prefix": "/v1/", "methods": ["POST", "PUT", "DELETE"]},
 "key": ["api_key"], "algorithm": "gcra", "rate_per_s": 100, "burst": 200,
 "scope": "region", "mode": "shadow", "on_store_failure": "local_fallback",
 "overrides": [{"api_key": "k_enterprise_42", "rate_per_s": 2000, "burst": 4000}]}
```

Validation rejects rules that match everything with a tiny limit, compiles match expressions
ahead of time, and computes the blast radius ("this rule would have denied 3.2% of yesterday's
requests") before it can leave shadow mode.

## 4. Data model and storage choice

| Access pattern | Rate (per region, peak) | Key | Store |
|---|---|---|---|
| Check + debit all rules of one key, atomically | 175,000/s | hash tag `{api_key}` | Redis Cluster, Lua script |
| Check + debit per-IP rules | 175,000/s | `{ip_prefix}` | Redis Cluster |
| Concurrency: acquire / release a slot | ~20,000/s | `{api_key}` | Redis sorted set |
| Daily/monthly quota | async | `(customer, period)` | Durable DB from usage events |
| Read rules and overrides | on change | `rule_id` | Config DB → pushed to gateways |
| Usage analytics | 175,000 events/s | `(rule, key, minute)` | Kafka → aggregates |

```text
rl:{k_123}:writes        -> TAT (int64 microseconds), PX TTL = time until the bucket is full again
rl:{k_123}:all           -> TAT for the key's overall limit (same hash tag, same slot, same script)
rl:{203.0.113.0/24}:ip   -> TAT
cc:{k_123}               -> sorted set of in-flight request ids scored by start time (concurrency)
quota_usage(customer_id, period, used, limit, updated_at)        -- durable, billing-grade
rules(rule_id, version, spec_json, mode, created_by, approved_by) -- versioned config
```

**Why Redis (or any single-threaded in-memory store with server-side scripts).** The operation is
read-compute-write on a few keys that must be atomic. A Lua script runs without interleaving, so the
check and the debit happen in one round trip with no locks or compare-and-swap loops. State is soft:
losing it means briefly over-admitting, not losing data, so asynchronous replication is fine.
**Partition key:** the rule key's hash tag, so every rule of one API key lands in the same Redis
Cluster slot (CRC16 of the tag mod 16,384: the remainder after dividing by 16,384, always 0 to
16,383) and one script can check them **all-or-nothing**: if the per-route rule passes but the
overall rule denies, nothing is debited.

**Quotas are different.** "1 M requests per month" is a commercial contract: count it from usage
events in a durable store (the [`17-payment-system.md`](17-payment-system.md) style of ledger),
enforce with a soft cached flag, never with a volatile Redis counter alone.

## 5. High-level design

```mermaid
flowchart LR
    C["Clients"] --> EDGE["Edge / CDN<br/>coarse per-IP limits, DDoS"]
    EDGE --> LB["Regional L7 LB"]
    LB --> GW["API gateway<br/>rule cache, deny cache,<br/>token leases, local fallback"]
    GW -- "Lua check, ~0.5 ms" --> R[("Redis Cluster<br/>per region, 7 shards")]
    GW --> SVC["Backend services<br/>concurrency limits,<br/>load shedding"]
    CFG["Rules API"] --> CDB[("Rules DB<br/>versioned")]
    CDB --> PUSH["Config distributor<br/>watch + push"]
    PUSH --> GW
    GW -- "usage events" --> K["Kafka"]
    K --> QA["Quota aggregator"]
    QA --> QDB[("Quota usage DB")]
    QA -- "over-quota flags" --> PUSH
    R -- "per-region counts, every 1 s" --> GS["Global sync<br/>for global rules"]
    GS -. "regional shares" .-> GW
```

- **Edge:** cheap, coarse limits by IP and subnet before TLS-terminated traffic costs anything;
  volumetric DDoS is the network's job.
- **Gateway:** evaluates rules from an in-memory copy; keeps a **deny cache** (key → denied until
  t) and **token leases** for hot keys (section 6.3); calls Redis for everything else; falls back
  to a local limiter when Redis is slow (section 6.4).
- **Redis Cluster per region:** GCRA state; replicas for failover.
- **Backend services:** their own concurrency limits and load shedders, because rate limits per
  customer cannot protect total capacity (section 12).
- **Config distributor:** pushes versioned rules; gateways keep the last good version if the push
  path fails.
- **Usage pipeline:** quota enforcement and customer-facing usage dashboards, asynchronously.

```mermaid
sequenceDiagram
    participant C as Client
    participant G as Gateway
    participant L as Local state
    participant R as Redis shard
    participant S as Service
    C->>G: POST /v1/charges, key k_123
    G->>L: deny cache and lease lookup for k_123
    L-->>G: no entry
    G->>R: EVALSHA gcra, keys rl k_123 writes and all, timeout 5 ms
    alt allowed
        R-->>G: allowed, remaining 41
        G->>S: forward request
        S-->>G: 200
        G-->>C: 200, X-RateLimit-Remaining 41
    else denied
        R-->>G: denied, retry after 1840 ms
        G->>L: deny k_123 until now plus 1840 ms
        G-->>C: 429, Retry-After 2
    else Redis timeout
        G->>L: local fallback bucket, limit divided by gateways
        L-->>G: allowed
        G->>S: forward request, flagged fail-open
    end
```

## 6. Deep dives

### 6.1 Which algorithm, per rule

Each algorithm keeps a different promise; [`reliability/`](../reliability/) section 8 verifies
each by brute force, and its accuracy table (all configured as "100 per second") is the evidence:

| Algorithm | State per key | Promise | Max in any 1-s window (bursty trace) | Use for |
|---|---|---|---|---|
| Token bucket / **GCRA** | one timestamp (GCRA) | average $r$, bursts up to $b$: any interval $d$ admits $\le b + rd$ | 1.79x measured with $b = 100$ (promise $b + r \cdot 1$ s = 200 = 2x); this doc's $b = 200$ promises 300 = **3x** | **Per-key API limits** |
| Fixed window | counter + window id | $\le N$ per aligned window | **2.00x** on the boundary attack | Daily/monthly quotas aligned with billing |
| Sliding log | every timestamp ($8N$ bytes) | exactly $\le N$ in any window | 1.00x (the only exact one) | Small exact limits: 5 logins / 15 min |
| Sliding window counter | two counters | $\le N + \text{prev} \cdot f$ (prev = count of the last window, $f$ = share of this window already elapsed) | 1.06x on this trace, but **1.99x on a ramp attack** | High-volume per-IP limits with window semantics; halve $N$ if an adversary picks the timing |
| Leaky bucket (queue) | a FIFO | output spaced $\ge 1/r$ | (it delays, not drops) | Shaping calls *to* a fragile downstream |

**Why the two-counter window leaks.** It admits while $\text{curr} + \text{prev} \cdot (1-f) \le N$,
as if last window's requests had been spread evenly. The ramp attack sends all 100 just before the
boundary, then a steady stream: as $f$ grows, the old 100 are discounted and about $100f$ more get
in, while all of them still lie inside one real second.

**Choice: GCRA for per-key limits.** It is the token bucket (`reliability_check.cpp` runs both on
12,000 decisions with exact fractions, because rounded decimals could make two correct limiters
disagree on a tie, and they agree on every one) but stores a single theoretical arrival time (TAT)
instead of tokens plus a timestamp, so one `GET`, a comparison and one `SET` implement it. TAT is
the moment the bucket is full again. Take 100/s, so one token every $T = 10$ ms, and $b = 2$: at
time 0 the first request moves TAT to 10 ms, the second to 20 ms, and a third is denied, because it
would need 30 ms of credit and the bucket holds $2 \times 10$; at 10 ms it fits. In general, with
$T = 1/r$, a request of cost $c$ at time $t$ is allowed iff $\max(\text{TAT}, t) + cT - t \le bT$,
which says "at least $c$ tokens are left", because the bucket holds
$b - (\max(\text{TAT}, t) - t)/T$ tokens. The script, checking every rule of one key all-or-nothing:

```lua
-- KEYS: the TAT keys of one API key's rules (same hash tag). ARGV: T_1, b_1, ..., T_n, b_n, cost
local now_s, now_us = unpack(redis.call("TIME"))     -- server time: gateway clocks never matter
local now = tonumber(now_s) * 1000000 + tonumber(now_us)
local n, cost = #KEYS, tonumber(ARGV[2 * #KEYS + 1])
local new_tat, wait = {}, 0
for i = 1, n do
  local T, b = tonumber(ARGV[2 * i - 1]), tonumber(ARGV[2 * i])
  local tat = math.max(tonumber(redis.call("GET", KEYS[i]) or now), now)
  local allow_at = tat + cost * T - b * T
  if allow_at > now then wait = math.max(wait, allow_at - now) end
  new_tat[i] = tat + cost * T
end
if wait > 0 then return {0, wait} end                -- denied: nothing debited
for i = 1, n do                                       -- %d: avoid Lua's 14-digit float formatting
  redis.call("SET", KEYS[i], string.format("%d", new_tat[i]), "PX",
             math.ceil((new_tat[i] - now) / 1000))
end
return {1, 0}
```

`wait` is the exact `Retry-After`. The TTL equals the time until the bucket is full again, after
which a missing key and a full bucket are the same thing, so idle keys cost no memory. Using
Redis `TIME` instead of the gateway's clock removes clock skew between gateways as an error
source (since Redis 5 scripts are replicated by their effects, the only mode in Redis 7, so the
non-deterministic `TIME` call is safe on replicas).

**Burst is a product decision, not a detail.** A customer limited to "100/s" with $b = 200$ can
send 200 in the first instant and 100 more during that second: $b + r \cdot 1\text{ s} = 300$, 3x
the nominal rate in a 1-s window (the token-bucket row's 1.79x was measured with $b = 100$, whose
promise is 2x). Publish both numbers. If the protected resource cannot absorb bursts, use a small
$b$ or a sliding **log**; the sliding window *counter* still admits 1.99x to an attacker who ramps
across a window boundary ([`reliability`](../reliability/) section 8).

### 6.2 Where to count: central, split, synced or leased

One key's requests arrive at 23 gateways per region. The four options, with the measurements
from `simulate_distributed` in [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)
(10 nodes, a key limited to 100/s, Poisson demand, 60 s):

| Option | How it works | Admitted / limit | Store round trips | Pros | Cons | Use when |
|---|---|---|---|---|---|---|
| Central counter | Every request runs the Lua check | 1.00 at 300/s demand | 18,095 (one per request) | Exact | RTT on every request; hot keys hit one shard | Low/medium volume keys, security limits |
| Static split | Each of N nodes enforces limit / N locally | 1.00 uniform; **0.75** if half the traffic is pinned to one node (at 150/s demand) | 0 | Free, no dependency | Under-admits skewed traffic (sticky connections) | Fallback mode only |
| Local + sync every S | Nodes admit against last global count + own count, push deltas every S | 1.03 (S = 10 ms), 1.27 (100 ms), 2.93 (1 s) | 60,072 / 6,370 / 1,120 | No RTT on the request path | Overshoot $\approx \text{demand} \cdot S$; frequent syncs cost more than central | Very high volume where +10–30% is fine |
| **Token leases** | A node takes a batch of tokens from the central bucket and spends them locally | $\le 1.0$ (tokens pre-debited); slight under-admission | one per lease | Exact upper bound, few round trips | Leased-but-unused tokens wasted; lease sizing | **Hot keys** |

Where the 0.75 comes from: each of the 10 nodes may admit 10/s. The pinned node sees 82.5/s and
admits 10; the other nine see 7.5/s each and admit ~7.2: $10 + 9 \times 7.2 = 75$ of the allowed 100.

The overshoot of local + sync follows from the blind interval:
$\text{admitted} \approx \min(\text{demand}, \text{limit} + \text{demand} \cdot S)$; at 300/s and
$S = 100$ ms it predicts 1.30x and the simulation measures 1.27x. And syncing is not free:
10 nodes every 10 ms is 1,000 round trips/s, more than the central counter's 300/s at that demand.

**Choice: a hybrid by key volume.** Central GCRA for the vast majority of keys (exact, ~0.5 ms);
**token leases** for keys whose rate exceeds ~1% of a shard's capacity (section 6.3); static split
only as the fallback when Redis is unreachable (section 6.4). Local + sync is reserved for global
cross-region rules (section 6.5), where the alternative is a 100 ms RTT.

### 6.3 Hot keys and cheap rejection

An abusive key sending 200,000 req/s lands entirely on the shard owning `{k_abuser}`: 2.5x that
shard's capacity, and every innocent key co-located on that shard (1/7 of all keys) now sees
timeouts. This is the hot-key problem of [`caching/`](../caching/) section 11 with an adversary
choosing the key.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Bigger shards | Vertical scaling | Simple | One key is still one thread | Never sufficient |
| **Deny cache** | After a denial, the gateway remembers "denied until $t$" (exact from GCRA) and rejects locally | A denied key costs ~0 remote calls until $t$ | For a key just over its limit, $t$ is only $1/r$ away | **Always** |
| **Token leases** | A gateway seeing a key above a threshold leases $L \cdot P / G$ tokens for a period $P$ ($L$ = limit per second, $G$ = number of gateways) | Calls drop from the request rate to $G/P$ | Under-admission when demand shifts between gateways; adaptive lease sizes fix most of it | Hot legitimate keys and attackers alike |
| Edge per-IP limits | Coarse limits at the CDN or L4 | Cheapest rejection | Coarse; NAT and IPv6 complicate per-IP keys | First layer |
| Hot-key detection | Space-Saving top-k per gateway ([`partitioning/hotkeys.hpp`](../partitioning/hotkeys.hpp)) | Finds keys to switch to leases | Detection lag of seconds | Always on |

**The numbers.** For a key limited to $L = 50{,}000$/s across $G = 23$ gateways with $P = 100$ ms,
each gateway leases $\sim 50{,}000 \times 0.1 / 23 \approx 217$ tokens per period: store calls fall
from 50,000/s to $23 / 0.1 = 230$/s. For the attacker at 200,000 req/s against a limit of
1,000/s, leases cap its shard cost at 230 calls/s and its 199,000 rejections/s cost one in-memory
lookup each on the gateways. Cost asymmetry restored: a rejection costs a ~100 ns in-memory
lookup instead of a ~0.5 ms round trip.

**The deny cache alone is not enough** for a key slightly over its limit: GCRA says "retry in
1 ms", so every gateway still calls once per millisecond (23,000 calls/s). Leases fix this;
alternatively, deny for `retry_after` or 50 ms, whichever is longer, and accept a small
under-admission for a key that is already misbehaving.

**Nor does it help against invalid keys.** The cheapest 10x flood sends a fresh random API key on
every request: each key is new, so the deny cache never hits, and validating it would cost a
key-store lookup per request (1.75 M/s per region). Put a **Bloom filter of valid API keys** on
every gateway: 1% false positives cost $-\ln 0.01 / (\ln 2)^2 = 9.6$ bits per key, so $10^7$ keys
need $9.6 \times 10^7$ bits, ÷ 8 = **12 MB**
([`probabilistic/bloom.hpp`](../probabilistic/bloom.hpp)), rebuilt and pushed with the config every
few minutes (new keys are also added incrementally; revoked keys still pass the filter and are
caught by the authoritative lookup). A key the filter rejects gets a local 401 at ~100 ns; only
the 1% false positives reach the key store, and a short-TTL **negative cache** of those stops a
repeated bad key from costing more than one lookup. 1.75 M/s of garbage keys becomes ~17,500
lookups/s, plus edge per-IP limits on 401 rates.

### 6.4 Failure semantics: the limiter must not take the API down

The limiter sits in front of everything, so its failure modes are the API's failure modes.

| Failure | Option | Consequence |
|---|---|---|
| Redis slow (p99 spikes) | Strict 5 ms timeout + circuit breaker per shard ([`reliability/resilience.hpp`](../reliability/resilience.hpp) `CircuitBreaker`) | Callers never wait more than 5 ms for a decision |
| Redis unreachable, rule is a fairness/API limit | **Fail open to a local fallback**: static split, limit / G per gateway | Accuracy degrades to the static-split row (0.75–1.0x), never "unlimited" |
| Redis unreachable, rule is a security limit (login, OTP, password reset) | **Fail closed** (or a very conservative local limit) | Some legitimate logins fail; no brute-force window |
| Redis primary fails over to an async replica | Accept | Recent TAT updates lost: each affected key can briefly get up to one extra burst ($b$); bounded and self-healing |
| Config push delivers a bad rule | Last-good-version pinning, staged rollout, automatic rollback on 429-rate anomalies | A typo'd rule can deny 100% of traffic globally in seconds: the riskiest change in the system |
| Gateway restarts | Local state (deny cache, leases) lost | Leases expire unused (slight under-admission); no correctness issue |

Why not make the counter store strongly consistent (Raft-replicated counters, a lock per key)?
Because the cost (a consensus round per request, see [`consensus/`](../consensus/) on commit
latency) buys exactness you don't need: losing a few hundred milliseconds of counts on a
failover over-admits one burst. Rate limiting is the canonical case for **soft state**:
eventually right, always available. Locks such as Redlock are a particularly poor fit: their
safety depends on timing assumptions ([`consensus/lock.hpp`](../consensus/lock.hpp) shows why fencing
tokens are needed), and you would be adding a lock to every API call.

**Shadow mode** is the other half of safety: every new rule or limit change runs in `mode:
shadow` first, logging "would have denied" decisions per key, then enforces for 1% of gateways,
then everywhere. Stripe describes rolling out its limiters this way ("dark launch").

### 6.5 Global limits across regions

A customer with a global limit of 1,000/s sends traffic to three regions. Exactness would need a
synchronous cross-region round trip per request (70–150 ms): unacceptable.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Home region | All checks for a key go to its home region | Exact | +70–150 ms for remote traffic; home-region outage blocks the key | Never on the request path |
| Static regional split | Each region enforces 1,000 / 3 | Simple, no coordination | A customer at their limit with 90% of traffic in one region gets ~43% of it (333 + 50 + 50) | Customers pinned to a region |
| **Demand-weighted split** | Every 1 s each region publishes its per-key admitted counts (a G-counter per region, [`replication/crdt.hpp`](../replication/crdt.hpp)); each region's share is recomputed from recent demand | Converges to the right split in seconds; no request-path RTT | Under-admits for ~1 sync interval when demand shifts; overshoots only if regions borrow unused capacity from stale views | **Default for global rules** |
| Central lease server | Regions lease capacity from a global allocator (Google's Doorman works this way) | Bounded total, explicit fairness policies | Another critical service; lease RTT on refresh | Shared global resources (a downstream with fixed capacity) |

**What goes wrong, and in which direction.** Shares computed from one snapshot always sum to 1,000,
so a pure *shift* of demand (500/s moves from region A to region B) cannot overshoot: B is still on
its old, small share and **under-admits** for one interval plus the RTT (~1.1 s) while A's share
goes unused. To avoid those false 429s, implementations let a region borrow the unused slack,
allowance = 1,000 − (others' last-seen admitted). That brings overshoot back, but only when several
regions rise *concurrently* from stale views: region C, last seen at 333/s, goes quiet while A and B
both surge; each computes $1{,}000 - 333 = 667$, and together they admit $2 \times 667 = 1{,}333$ in
that interval (1.33x). The **conservative headroom** fix: each region may use its own last-seen
admitted count plus only $1/3$ of the slack, $(1{,}000 - \sum \text{last-seen}) / 3$ (here $0 + 222$
for A and B, $333 + 222$ for C), so even if all three regions surge at once the total stays ≤ 1,000
(the last-seen counts plus three thirds of the slack are exactly 1,000), **provided all three
compute from the same snapshot**. Mixed snapshots break it. Say the last interval's counts (A, B, C)
were (0, 0, 333) and the new ones are (222, 222, 0). A has the new ones: $222 + 556/3 = 407$. B
still has the old A and C, but uses its live 222: $222 + 445/3 = 370$. C uses its live 0 with the
old zeros of A and B: $1{,}000/3 = 333$. Together they allow 1,110. So snapshots are
**epoch-numbered**: every region computes epoch $e$'s allowance from epoch $e$'s reports only, using
its *own* count from epoch $e$ (not its live count), and all switch at the same epoch boundary. A
region still missing a peer's report for epoch $e$ does not take any slack: it keeps its previous
allowance capped at its own count of epoch $e$, which is never above the share the others assume it
has, so the sum still fits (the cost is a few false 429s in that region for one interval). The price
of the scheme is a slower ramp (a surging region gains a third of the slack per interval, so it
reaches a new share in a few seconds instead of one: after 3 intervals $(2/3)^3 = 0.30$ of the gap
is left). For most commercial limits either error is invisible; where it isn't, the limit is
regional by contract.

**Ask whether the global limit is even a requirement:** most customers are fine with
"1,000/s per region", which needs no cross-region coordination at all.

## 7. Scaling and evolution

**At 10x (3.5 M req/s).** Remote checks grow to 3.5 M/s per region: ~63 primaries. Before buying
them, move more traffic to local decisions: leases for every key above ~100/s, which covers most
of the request volume because volume is Zipf-distributed across keys. Gateways scale linearly.

**At 100x.** Per-request central checks become the exception: leases or local + sync for nearly
all volume, central GCRA only for low-volume and security keys. The edge enforces coarse limits
in hundreds of PoPs with synced counters (Cloudflare's design point). Rules may reach millions
(per-customer, per-route): compile them into a decision tree or hash index per route instead of
evaluating linearly.

**Evolution path.** v1: gateway library + regional Redis + GCRA, shadow mode. v2: deny cache,
leases, local fallback. v3: global demand-weighted rules, cost-based limits (LLM tokens, GraphQL
points), adaptive limits driven by backend health. Each step is independent and reversible.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Redis shard down | Timeouts, breaker opens | Replica promotion; meanwhile local fallback | Limits approximate for ~10–30 s |
| Whole regional Redis down | All breakers open | Static split per gateway (fail open) or closed for security rules | Over/under-admission within 0.75–1.0x; logins may fail |
| Hot shard (abusive key) | Shard CPU, top-k sketch | Deny cache + leases; move the key's slot if needed | None for others once leases engage |
| Bad rule pushed | 429 rate per rule jumps | Auto-rollback to last good version; staged push | Seconds of false 429s for a slice |
| Config distributor down | Push lag metric | Gateways keep last good rules | New rules delayed |
| Clock jump on a gateway | n/a | Redis `TIME` used for decisions; leases expressed in Redis time | None |
| Retry storm after 429s | Request rate per key spikes, `Retry-After` ignored | Deny cache absorbs it locally; jittered `Retry-After` | None for others |
| Region failure | Probes | Remaining regions sized for 50% of global peak each; global rules' shares recomputed | Brief under-admission on global rules (~1 s: the shifted demand meets the old shares) |

## 9. Security, privacy and abuse

- **Identity before limits:** limits keyed on a client-chosen value (an `X-User-Id` header) are
  bypassable. Key on authenticated identity, API key, or network attributes the client cannot
  forge (the TCP source address as seen by your edge, not `X-Forwarded-For` from the client).
- **IP keys:** NAT puts thousands of users behind one IPv4 address; IPv6 gives one user 2^64
  addresses. Limit IPv4 per /32 with generous limits and IPv6 per /64 (or /56), and prefer
  authenticated keys whenever available.
- **Credential stuffing:** per-account limits (exact, sliding log), per-IP and per-subnet limits,
  and global anomaly limits ("failed logins/s across the fleet").
- **Enumeration via headers:** `X-RateLimit-Remaining` on unauthenticated endpoints can leak
  whether an account exists (different limits for valid vs invalid users); keep limits uniform.
- **Privacy:** keys may be personal data (user IDs, IPs); short TTLs on state, hashed keys in
  logs, aggregated usage only.

## 10. Observability and SLOs

| SLI | SLO / alert |
|---|---|
| Decision latency at the gateway (allow path) | p99 < 2 ms |
| Decisions made in fallback mode | < 0.1% over 1 h; page if > 5% for 5 min |
| False-deny rate: 429s to keys below their configured limit (sampled exact recount offline) | < 0.01% |
| Overshoot: admitted / policy allowance ($b + r \cdot 1$ s) for top keys over 1-s windows | < 1.1 for keys on leases |
| Rule propagation time | 99% of gateways within 10 s |
| Redis shard CPU and slot-level ops/s | alert at 70% |

Dashboards: 429s per rule and per top customer (a sudden jump after a deploy means a bad rule,
not bad customers), shadow-mode "would deny" counts, top-k keys by request rate, lease
utilization, deny-cache hit rate. Per-customer usage graphs are also a support tool: "why am I
limited?" should be answerable from a dashboard.

## 11. Cost

Approximate on-demand list prices (labelled): small memory-optimized Redis node (~13 GB) ~\$150/month;
 4-vCPU gateway ~\$100/month; a managed per-request WAF/rate-limit product ~\$0.60 per
million requests.

| Item | Arithmetic | \$/month |
|---|---|---|
| Redis, 3 regions | 14 nodes x 3 x \$150 | 6,300 |
| Gateway CPU for rule evaluation | ~5% of 69 gateways x \$100 | ~350 |
| Usage pipeline (Kafka + aggregator) | ~175,000 events/s per region, batched | ~4,000 |
| **Total, self-built** | | **~11,000** |
| Managed per-request product for all traffic | 10 B/day x 30 = 300 B requests x \$0.60 / M | **~180,000** |

At this volume building is ~16x cheaper than a per-request managed product; at 10 M requests/day the
managed product costs ~\$180/month and building is absurd. The flip point is the build-vs-buy
answer: \$11,000 ÷ \$0.60 per million ≈ 18 B requests a month, about 600 M a day. **Main lever for
the self-built version:** remote checks per request. Leases for every key above ~100/s cut Redis ops
by an order of magnitude, and the deny cache makes attacks nearly free. The more important cost is
the one avoided: abusive traffic reaching backends that cost far more per request than the limiter.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Token bucket per user in Redis | Separates rate limits, quotas, concurrency limits; per-rule accuracy and failure mode | Separates customer fairness from capacity protection and builds both; limits as a published contract (burst, headers, Retry-After) |
| Data and storage | INCR + EXPIRE or a token bucket hash | GCRA in one Lua call, all-or-nothing across rules via hash tags; quotas in a durable store | Treats counter state as soft by design and argues why consensus would be wasted |
| Scaling | Shard Redis | Overshoot formula for local + sync; leases for hot keys; deny cache | Makes rejection orders of magnitude cheaper than admission; edge-to-service layering; Zipf of keys drives which keys get leases |
| Failure handling | Fail open | Fail open vs closed per rule; local fallback; timeouts | Config pushes as the top risk: shadow mode, staged rollout, auto-rollback; static stability |
| Cost / operability | Not discussed | Redis node count | Build vs buy flip point with arithmetic; support tooling for "why was I limited?" |
| Evolution | Not discussed | Global limits | Questions whether global exactness is a real requirement; roadmap to cost-based and adaptive limits |

**Principal-only insights:**

1. **Rate limits are not overload protection.** 10,000 customers each under their limit can still
   exceed your capacity. You need per-customer limits (fairness), concurrency limits, and
   priority-aware load shedding (Stripe's four limiters; the adaptive throttling in
   [`reliability/resilience.hpp`](../reliability/resilience.hpp)). Say this unprompted.
2. **Accuracy is a budget you spend in round trips.** Write the overshoot formula, decide per rule
   how much exactness is worth, and lower the configured limit to absorb the expected overshoot
   instead of paying for exactness everywhere.
3. **The limiter's riskiest component is its config, and its blast radius is the whole API.** A
   bad rule is a global outage delivered in seconds; rule changes deserve the same rollout
   discipline as code. Split the Redis fleet and the rule rollout per cell (a slice of gateways
   and customers), so a hot shard, a bad Lua deploy or a bad rule hurts one cell, and hold the
   limiter's decision path to a stricter availability target than the API it fronts.
4. **Asymmetry is the security property.** If rejecting costs as much as serving, an attacker wins
   by being rejected. Measure the cost of a 429 and keep it near zero.
5. **Changing an algorithm is a breaking API change.** Switching a customer from token bucket to
   sliding window removes the bursts their integration relies on. Version policies and announce
   changes like any other API contract.

## 13. Common mistakes and red flags

- Jumping to "Redis INCR with EXPIRE" (a fixed window, 2x at the boundary) without stating the
  promise it keeps.
- A synchronous call to a central store for every request, including rejected ones, with no plan
  for hot keys or attacks.
- Debiting rule A when rule B denies the same request (non-atomic multi-rule checks).
- Fail closed everywhere ("security first") so a Redis blip takes the API down; or fail open
  everywhere, including login limits.
- Using the gateway's clock in a shared counter (skew between gateways becomes admission error).
- Treating per-customer limits as capacity protection.
- No `Retry-After`, causing retry storms; or limits keyed on spoofable headers.
- Proposing consensus or distributed locks for counters.

## 14. Follow-up questions

1. Token bucket or sliding window for a public API?
   <details><summary>Answer</summary>

   Token bucket (GCRA) when you want "average r, bursts up to b": friendly to real clients, cheap
   (one timestamp), and the burst is explicit. When the promise must be "never more than N in any
   window" (security limits, fragile downstreams), only the sliding **log** keeps it exactly
   (8N bytes per key). The two-counter sliding window approximation is cheap and ~1.06x on normal
   traffic, but an attacker who ramps across a boundary gets 1.99x; if you use it for adversarial
   keys, configure N/2. Publish which one you use: their worst-case 1-s admission differs
   ($b + r$ for the bucket, $N$ for the log, nearly $2N$ for the counter).

   </details>

2. Why GCRA instead of storing tokens and a timestamp?
   <details><summary>Answer</summary>

   Same decisions (it is the token bucket expressed as a theoretical arrival time), half the state,
   and the update is a single compare-and-set of one value with an exact retry time as a
   by-product. In Redis that is one short Lua script and a TTL equal to the time until the bucket
   is full, so idle keys vanish.

   </details>

3. A request matches three rules. Two pass, one denies. What do you debit?
   <details><summary>Answer</summary>

   Nothing. Compute all decisions first, then commit only if all pass, in one atomic script. That
   requires the rules' keys to live on the same shard: use a common hash tag (the API key). Rules
   on different keys (per-IP vs per-key) are checked in sequence, cheapest and most likely to deny
   first, accepting a tiny over-debit across them.

   </details>

4. Redis is down for 30 seconds. What happens to traffic?
   <details><summary>Answer</summary>

   Calls time out at 5 ms, breakers open in under a second, gateways switch to local fallback
   buckets (limit / number of gateways). API limits stay approximately enforced (0.75–1.0x of the
   limit under skew), security limits fail closed. Replicas are promoted; lost recent state
   over-admits at most one burst per key. Alert, but do not page customers.

   </details>

5. A customer says they get 429s at 60 req/s with a limit of 100/s. How do you debug?
   <details><summary>Answer</summary>

   Check: which rule denied (the 429 body names it); whether a second rule (per route, per IP)
   is tighter; burst size (with $b = 100$, a burst of 150 loses 50 at once although the average is
   only 60/s; afterwards nothing is denied, because 100/s refill is more than 60/s used);
   whether their requests have a cost > 1; whether traffic is pinned to one gateway while in
   fallback (static split under-admits); and whether they share the key across many workers.
   Per-key usage dashboards answer this in minutes.

   </details>

6. How do you roll out a new limit without hurting customers?
   <details><summary>Answer</summary>

   Shadow mode first: log "would deny" per key for a week, notify the customers who would be
   affected, then enforce for a small fraction of gateways, then everywhere, with automatic
   rollback if 429s per rule spike. Overrides for known heavy customers before enforcement.

   </details>

7. How do you limit concurrent requests rather than rate?
   <details><summary>Answer</summary>

   A semaphore per key: a sorted set of in-flight request IDs scored by start time; acquire if
   the cardinality is below the limit, release on completion, and evict entries older than the
   request timeout so crashed gateways don't leak slots. Useful for expensive, long requests
   (exports, LLM generations) where rate does not reflect load.

   </details>

8. How do you rate-limit an LLM API by tokens when the output length is unknown?
   <details><summary>Answer</summary>

   Debit an estimate at admission (prompt tokens + max_tokens or a predicted length), then settle
   the difference when the response completes (refund or extra debit, which may push the TAT into
   the future). Combine with a concurrency limit, since one request can hold a GPU for seconds.
   See [`24-llm-serving-platform.md`](24-llm-serving-platform.md).

   </details>

9. Why not put the limit in the client SDK?
   <details><summary>Answer</summary>

   Client-side limiting is a courtesy (it smooths well-behaved clients and reduces 429s) but
   never enforcement: clients can be modified or ignore it. Use it together with server-side
   limits, and with client-side adaptive throttling (the Google SRE formula) to stop sending when
   the server is rejecting.

   </details>

10. How would you enforce a global 1,000/s limit across three regions?
    <details><summary>Answer</summary>

    First ask whether a per-region limit is acceptable. If not, each region enforces a share,
    recomputed every second from demand exchanged as per-region counters (G-counters). A demand
    shift under-admits for about one interval; overshoot needs concurrent surges from stale views
    (two regions each borrowing the same 667 of slack: 1,333), so cap borrowing at a third of the
    slack per region (section 6.5). A central lease server (Doorman-style)
    gives a strict upper bound at the cost of another critical dependency.

    </details>

### Variants to practice

1. **The limit is a prepaid quota: a customer buys 10 M requests, and the API must never serve one
   beyond the balance, even during a counter-store failover.**

   <details><summary>What changes</summary>

   Section 6.4 treats counters as soft state that may over-admit one burst on failover and fails
   open to a static split; a prepaid balance is money, so neither is allowed. Keep the balance in a
   consensus-replicated, ledger-backed store ([`17-payment-system.md`](17-payment-system.md)) and
   let gateways lease blocks of it, the token-lease row of section 6.2 with a durable source: tokens
   are debited before they are spent, so admitted/limit ≤ 1.0 survives any crash. Crediting unused
   tokens back is the subtle part: a gateway that crashes mid-lease cannot report its remainder, so
   at expiry the ledger counts the whole lease as spent and **reconciles later from usage events**
   (each tagged with `lease_id`, emitted durably by the serving backend): once the usage stream has
   passed the lease's expiry plus its maximum lag, credit back lease − counted usage. The customer
   is briefly under-served by at most one outstanding lease, never over-served. With 1,000-request
   leases a region at 175,000 req/s makes ~175 durable writes/s, trivial for a Raft group ([`consensus`](../consensus/)); shrink lease
   sizes as a balance nears zero so 69 gateways do not strand the last 69,000 requests. When the
   ledger is unreachable and leases run out, this rule fails closed: it is a billing boundary, while
   the GCRA fairness limits in front of it still fail open.

   </details>

2. **A security limit, 5 failed logins per account per 15 minutes, must hold worldwide although logins
   arrive in all three regions.**

   <details><summary>What changes</summary>

   A per-region copy of the limit triples the budget to 15 guesses, and the demand-weighted split of
   section 6.5 lets an attacker who surges in two regions at once overshoot from stale views (both
   borrow the same slack), which for a limit of 5 can be the whole limit again. Here the home-region
   row that section 6.5 rejects for the request path becomes the answer: each account has a home region, its exact
   sliding-log check runs there, and a login from elsewhere pays one cross-region round trip (70–150
   ms). That is affordable because logins are a tiny share of traffic and already spend ~100 ms or
   more on password hashing, unlike API calls. If the home region is unreachable the rule **fails
   closed** for password attempts (or allows only a stronger factor such as a passkey or an emailed
   link): a "1 attempt per region" fallback looks safe but, after 4 attempts counted at home, three
   regions add 3 more, 7 > 5 worldwide. That is the per-rule failure semantics of section 6.4
   ([`reliability`](../reliability/) section 9).

   </details>

3. **The limiter must protect a shared database that collapses above 50,000 queries/s in total,
   whichever customers send them.**

   <details><summary>What changes</summary>

   Per-key GCRA cannot do this: principal insight 1 of section 12 says thousands of customers each
   under their limit can still exceed capacity. The protected quantity becomes in-flight work: by
   Little's law 50,000 queries/s at 20 ms is 1,000 concurrent queries (each holds a slot for 0.02 s,
   so $50{,}000 \times 0.02$ are busy at any moment), so the rule becomes a concurrency limit, split
   over the 69 gateways of section 11 (~14 slots each) and redistributed by demand through a central
   lease server, the Doorman row of section 6.5. Because the database slows down before it
   collapses, make the limit adaptive (AIMD, which adds a slot after a good interval and halves the
   slots after a bad one, or a latency-gradient controller that removes slots when p99 rises) and
   shed by priority when slots run out, so checkout queries keep their slots while batch exports
   wait ([`reliability`](../reliability/) section 6). Per-customer GCRA stays in front for fairness;
   it just stops being mistaken for protection.

   </details>

4. **Customers change their own limits through a self-serve plan page, every API key has its own rule
   (10 M rules), and a change must apply within 1 second.**

   <details><summary>What changes</summary>

   Section 2 pushes 50 MB of rules to every gateway with < 10 s propagation; 10 M rules at ~500 B is
   5 GB, which no longer belongs in every gateway's memory or in a global push. Store each key's
   rule next to its counters under the same hash tag, so the Lua script of section 6.1 reads the
   rule and the TAT in one atomic call: a change is visible on the very next request, and ~5 GB more
   Redis memory per region is cheap next to the 3 GB of counter state. Gateways cache rules only for
   hot, leased keys and invalidate them from a change stream ([`caching`](../caching/) section 8). A
   self-serve edit touches one key, so it can skip the staged rollout of section 6.4; rules that can
   deny everyone keep it.

   </details>

## 15. Real-world references

- **Stripe:** Paul Tarjan, *Scaling your API with rate limiters*, Stripe blog, 2017: four
  limiters (request rate via token bucket, concurrent requests, fleet-usage load shedder,
  worker-utilization load shedder), built on Redis and launched dark first. Summarized as a case
  study in [`reliability/`](../reliability/) section 16.
- **Cloudflare:** *How we built rate limiting capable of scaling to millions of domains*,
  Cloudflare blog, 2017: the sliding window counter approximation (two counters per key) at the
  edge, with a reported error on real traffic far smaller than on adversarial traces.
- **Envoy / Lyft:** the open-source global rate limit service (originally `lyft/ratelimit`,
  now under `envoyproxy`), a Go service with Redis-backed counters that Envoy proxies call with
  descriptor lists: the model for the `Check` RPC above.
- **GitHub:** *How we scaled the GitHub API with a sharded, replicated rate limiter in Redis*,
  GitHub blog, 2021. GitHub's public limits are a good reference point: 5,000 REST requests per
  hour for authenticated users and a points-based (cost) limit for GraphQL.
- **Google:** *Handling Overload* and *Addressing Cascading Failures*, Site Reliability
  Engineering (O'Reilly, 2016): per-customer quotas versus overload, client-side adaptive
  throttling. **Doorman** (open-sourced by YouTube/Google): a global, cooperative, lease-based
  capacity allocator.
- **GCRA:** Brandur Leach, *Rate Limiting, Cells, and GCRA*, 2015, and the `redis-cell` module;
  GCRA originates in ATM traffic management.
- **AWS API Gateway** documents token-bucket throttling with rate and burst per account, stage
  and method; **NGINX** `limit_req` implements a leaky bucket; **Shopify** documents a leaky
  bucket model for its Admin API.
- **IETF:** the httpapi working group's *RateLimit header fields for HTTP* draft.
- **AWS Builders' Library:** *Fairness in multi-tenant systems* and *Using load shedding to avoid
  overload*: why quotas, admission control and shedding are separate mechanisms.
