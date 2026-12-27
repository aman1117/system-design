# Design a real-time fraud / risk scoring platform (Stripe Radar / Uber-style)

> **Asked at:** Stripe, Adyen, PayPal, Block, Uber, Airbnb, DoorDash, Amazon, Shopify, Coinbase, banks and card issuers, any marketplace that moves money · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** core: [`stream_processing`](../stream_processing/) (sliding windows, keyed state, as-of joins for point-in-time training data), [`probabilistic`](../probabilistic/) (Count-Min velocity, HyperLogLog distinct counts, sampling), [`observability`](../observability/) (experiment statistics, drift and SLO monitoring), [`security`](../security/) (fail-open vs fail-closed when a security dependency is down, abuse, audit logs); also [`reliability`](../reliability/), [`caching`](../caching/), [`replication`](../replication/), [`messaging`](../messaging/), [`api_design`](../api_design/), [`architecture`](../architecture/), [`partitioning`](../partitioning/), [`estimation`](../estimation/)
> **Prerequisite reading:** [`stream_processing/stream.hpp`](../stream_processing/stream.hpp) (`SlidingWindows`, `temporal_join`), [`probabilistic/cms.hpp`](../probabilistic/cms.hpp) and [`probabilistic/hll.hpp`](../probabilistic/hll.hpp), [`security/degraded.hpp`](../security/degraded.hpp) (bounded staleness, fail open or closed), [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp), [`observability/experiments.hpp`](../observability/experiments.hpp), [`architecture/feature_flags.hpp`](../architecture/feature_flags.hpp); the payment flow it sits inside, [`17-payment-system.md`](17-payment-system.md); the companion ML repo's [evals module](https://github.com/aman1117/ml/tree/main/evals) sections 10 and 12 (calibration, leakage)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Fraud scoring looks like "a classifier behind an API", and the classifier is the easy part. The
hard parts are about time and about what you cannot observe. Features must reflect an attack that
started four seconds ago; training data must contain exactly what the scorer knew at decision
time; labels arrive weeks later, and never for the transactions you blocked; the adversary reads
your decisions and adapts within days; and when the scorer is down, every payment still needs an
answer. A principal answer turns each of those into a mechanism with a number: a window, a
maturity curve, an exploration budget, an expected-cost threshold, a failure tier.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: what is scored (payments, payouts, logins), actions (allow, block, review, challenge), latency budget, who bears the loss, label sources | You ask who pays for a mistake in each direction |
| 5–10 | Estimates: scores/s, counter updates/s, state size, labels per day, money per point of precision | QPS is small; state, labels and money are not |
| 10–15 | API (score with an idempotency key, reasons, labels, rules backtest), data model (counters, decision log, labels) | The decision log is the training set |
| 15–22 | High-level design: synchronous scoring path, streaming features, label and training loop, review | Two clocks: milliseconds and weeks |
| 22–40 | Deep dives: velocity features, point-in-time data and label delay, feedback loops, decision policy and explanations, failure policy and rollout | Trade-offs with arithmetic |
| 40–45 | Drift, cost (people and losses dominate), evolution | Thresholds and exploration budgets as product decisions |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| What is scored: card payments only, or also payouts, refunds, signups, logins? | Money leaving the platform is irreversible and wants fail-closed; card pay-ins have chargebacks as labels (variant 2 changes this) |
| Which actions exist: allow, block, manual review, step-up (3-D Secure challenge)? | A challenge is a cheap middle action that also produces a label; review needs a capture delay |
| Latency budget? | The scorer sits inside the payment confirm call of [`17-payment-system.md`](17-payment-system.md), whose own overhead budget is 300 ms p99 |
| Who bears the loss? | For card-not-present fraud the merchant usually pays the chargeback plus a fee; a false decline costs the merchant a sale and the platform its fee and reputation |
| Do merchants write their own rules and choose their own risk tolerance? | Per-merchant rules and thresholds turn the rules engine into a multi-tenant product |
| What labels exist and how late? | Fraud disputes arrive over weeks to months; early fraud warnings in days; reviewer verdicts in hours |
| Explanations: for whom? | Reviewers and merchants need reasons; the attacker must not learn the threshold |

**Functional requirements**

1. Score every payment attempt synchronously and return an action (allow, block, review,
   challenge), a risk score and reason codes.
2. Maintain streaming features: velocity counts and sums over sliding windows (attempts per card
   in 10 minutes, distinct cards per device in 24 hours, amount per customer in 7 days) for about
   ten entity types.
3. Rules engine: platform rules and per-merchant rules, versioned, backtestable on history,
   deployable in minutes, runnable in shadow.
4. ML models trained on point-in-time-correct data, with calibrated probabilities.
5. A human review queue with priorities and SLAs; verdicts feed back as labels.
6. Ingest labels: fraud disputes, early fraud warnings, reviewer verdicts, merchant reports.
7. Shadow, canary and ramp rollout for models and rules; drift and quality monitoring.
8. Every decision reproducible later: features, versions, rules fired, reasons.

**Non-functional requirements**

| Property | Target | Why |
|---|---|---|
| Scoring latency | p99 < 100 ms, p50 ~30 ms | Fits inside the payment path; the customer is waiting at checkout |
| Availability | Every attempt gets a decision, 99.99%; degraded decisions < 0.1% | A scorer outage must not become a payment outage |
| Feature freshness | Short-window velocity includes the current attempt; long windows < 10 s behind | Card-testing bursts are hundreds of attempts in minutes |
| Training-serving consistency | > 99.9% of logged feature values equal their recomputation | Skew silently destroys a fraud model |
| Decision audit | Every decision replayable for at least 2 years (assumed retention) | Disputes, merchant escalations, regulators |
| Review SLA | Resolved before the card authorization expires (~7 days; target 24 h) | An unreviewed hold becomes a lost sale |

**Out of scope (say it):** the payment state machine and ledger ([`17-payment-system.md`](17-payment-system.md)),
KYC and merchant onboarding risk, anti-money-laundering transaction monitoring (related, batch,
regulatory), and the dispute evidence workflow.

---

## 2. Back-of-the-envelope estimates

**Assumptions** (aligned with [`17-payment-system.md`](17-payment-system.md)): 50M successful
payments/day with 1.3 attempts each; average amount \$60; peak = 6x average (peak hour x Black
Friday); design headroom 3x peak because card-testing attacks that slip past edge limits arrive
as bursts; ~10 entities per attempt (card fingerprint, customer, email, device, IP, IP /24,
shipping address, BIN, merchant, card × merchant); 0.3% of attempts fraudulent before screening
(an assumption: real rates vary by an order of magnitude across merchants and verticals); the
current system blocks 75% of fraud by value with 50% precision. Two words used everywhere below:
**recall** is the share of all fraud that is blocked (146k of 195k a day = 75%), **precision** is the
share of all blocks that really are fraud (146k of 292k = 50%).

```math
\frac{50\text{M} \times 1.3}{86{,}400\ \text{s}} = \frac{65\text{M}}{86{,}400} \approx 752\ \text{scores/s avg};\quad \times 6 \approx 4.5\text{k/s peak};\quad \times 3\ \text{headroom} \approx 13.5\text{k/s}
```

| Quantity | Computation | Result |
|---|---|---|
| Counter updates | 10 entities × 3 aggregates (count, amount, distinct) per attempt × 4.5k/s | **135k/s peak**, 405k/s at headroom |
| Feature reads | one batched read of 10 entity records per attempt × 4.5k/s | **45k entity reads/s peak** |
| Short-window state (≤ 24 h) | 65M attempts × 10 entities = 650M entity-events × ~100 B of bucket entries | **~65 GB: RAM** |
| Long-window state (30 d) | 65M × 30 × 10 = 1.95 × 10¹⁰ entity-events × ~100 B | **~2 TB: SSD-backed KV** |
| Decision log | 65M × 4 KB (300 features, versions, reasons) | **260 GB/day, 95 TB/year** |
| Fraud attempted | 0.3% × 65M = 195k/day × \$60 | **\$11.7M/day** |
| Fraud that gets through | 25% × 195k = 48,750/day × (\$60 refunded + \$15 dispute fee) | **\$3.7M/day ≈ \$110M/month**, mostly borne by merchants |
| Legitimate attempts blocked | 146k fraud blocks at 50% precision → 146k good customers × \$60 | **\$8.8M/day** of good *volume* declined (some retry and succeed); at the 30% retail margin of 6.4 the merchants' lost margin is **~\$2.6M/day** |
| Labels per day | ~49k fraud disputes (the fraud you *missed*) + early warnings + ~2k reviewer verdicts | ~50k positives/day, weeks late |
| Training set | 60 days × (50k positives + 1% of 65M negatives = 650k) = 42M rows × 4 KB | **~170 GB**: trains in hours |
| Manual review | 0.01% of attempts = 6,500 cases/day × 3 min = 325 h/day ÷ 8-hour shifts | **~41 reviewers per day, ~60 on staff** |

**So what**

1. **Scoring QPS is small (4.5k/s); state and fan-in are not.** Each score touches ten entities
   and updates thirty aggregates, so the online feature store, not the model, sets the latency and
   the design.
2. **Short windows fit in RAM (65 GB), long windows do not (2 TB).** That split is the
   architecture of the feature store (6.1): synchronous in-memory counters for windows up to a
   day, a streaming job feeding an SSD store for 30 days.
3. **False declines equal fraud prevented in volume, not in cost.** At 50% precision the system
   blocks \$8.8M/day of fraud and \$8.8M/day of good sales. A blocked fraud saves the goods and the
   \$15 dispute fee (the price itself was never earned): at a 30% margin 146k × (\$42 + \$15) =
   ~\$8.3M/day. A declined good sale costs its margin, ~\$2.6M/day (plus the platform's fee and the
   customer's goodwill). For 90%-margin digital goods it is the other way round: the same blocks save
   only 146k × (\$6 + \$15) = ~\$3.1M/day and cost ~\$7.9M/day. So the threshold is a money decision
   that depends on amount and merchant margin (6.4), not an ML hyperparameter.
4. **Labels are few, late and only for what you allowed.** The training set is tiny (170 GB);
   label *timing* and *selection* are the constraints (6.2, 6.3).
5. **People and losses dominate cost.** ~60 reviewers and \$110M/month of fraud dwarf an
   infrastructure bill of tens of thousands of dollars (section 11).

---

## 3. API design

**Score** (internal gRPC, called by the payment API before it calls the PSP):

```protobuf
message ScoreRequest {
  string attempt_id = 1;           // idempotency key: a retry returns the stored decision
  string merchant_id = 2;
  int64 amount_minor = 3;
  string currency = 4;
  string card_fingerprint = 5;     // from the card vault; the scorer never sees the PAN
  string bin = 6;
  string card_country = 7;
  string customer_id = 8;
  bytes email_hash = 9;
  string device_id = 10;
  string ip = 11;
  bytes shipping_hash = 12;
  string flow = 13;                // checkout | recurring | payout | refund
  int32 deadline_ms = 14;          // the caller's remaining budget
}
message ScoreResponse {
  string decision_id = 1;
  Action action = 2;               // ALLOW | BLOCK | REVIEW | CHALLENGE
  int32 risk_score = 3;            // 0..99 for merchants; the calibrated probability stays internal
  string risk_level = 4;           // normal | elevated | highest
  repeated Reason reasons = 5;     // {code: "device_card_velocity", text: "card count on this device is unusually high"}
  string model_version = 6;
  string rules_version = 7;
  bool degraded = 8;               // decided by the fallback scorer (6.5)
}
```

**Idempotency matters twice.** A retried score must return the stored decision, and it must not
increment the velocity counters again, or every network retry looks like an attack. The scorer
keys both on `attempt_id`, the pattern of [`api_design/idempotency.hpp`](../api_design/idempotency.hpp):
an insert-if-absent of the attempt id guards the counter increments.

**Labels** (internal, from the PSP and dispute pipeline, reviewers and merchants):

```json
POST /internal/labels
{"attempt_id": "att_7", "type": "dispute_fraud", "source": "network",
 "event_time": "2026-10-08T14:03:11Z", "received_at": "2026-11-18T09:12:40Z", "amount_minor": 6000}
```

`type` is one of `dispute_fraud`, `early_fraud_warning`, `review_fraud`, `review_legit`,
`merchant_reported_fraud`; labels are append-only facts with both times, because the gap between
them is what the training join must model.

**Merchant rules with a backtest** (merchant API, OAuth, per-merchant rate limits):

```http
POST /v1/merchants/acct_42/rules:backtest
{"rule": "block if device_card_count_24h > 5 and amount > 20000", "window_days": 90}

200 OK
{"would_block": 1243, "of_which_fraud_at_maturity": 311, "blocked_volume_minor": 41230000,
 "false_positive_volume_minor": 30110000, "labels_mature_through": "2026-09-19"}
```

`labels_mature_through` tells the merchant the backtest is exact only for attempts old enough to
have their labels. **Review:** `POST /v1/reviews/{case_id}/resolve` with `{"verdict":
"fraud"}` and an idempotency key; resolution captures or voids the authorization in
[`17-payment-system.md`](17-payment-system.md).

---

## 4. Data model and storage choice

```text
payment_attempts (Kafka, by entity hash)  attempt_id, merchant_id, amount, currency, card_fp, bin, customer_id,
                                          email_hash, device_id, ip, shipping_hash, flow, event_time
hot_counters (RAM KV, 3 replicas)         "card:fp_91" -> {count, amount} per bucket: 10 s x 6, 1 min x 60, 1 h x 24;
                                          distinct ids: the 32 most recent (id_hash, last_seen) pairs
long_features (SSD KV)                    "card:fp_91" -> 30 daily buckets of count and amount, one HLL per daily
                                          pane for distinct counts (merged by register max over the window),
                                          profile (first_seen, dispute_count_asof)
decisions (Kafka -> lakehouse, append-only) decision_id, attempt_id, ts, features[~300], model_version, rules_version,
                                          rules_fired, p_fraud, action, propensity, degraded, reasons
labels (SQL + lakehouse)                  attempt_id, type, event_time, received_at, source, amount
review_cases (SQL)                        case_id, attempt_id, priority, sla_deadline, assignee, state, verdict
rules (SQL, versioned)                    rule_id, scope (platform | merchant_id), expression, action, version,
                                          status (shadow | active | retired)
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Increment and read short windows for 10 entities | 4.5k/s × 10, one pipelined call | `entity_type:value` | RAM KV, hash-partitioned |
| Read long windows and profiles | 45k reads/s | `entity_type:value` | SSD KV with a RAM cache, p99 < 10 ms |
| Update long windows | 135k updates/s | `entity_type:value` | Stream job keyed by entity, writing the SSD KV |
| Append decisions | 4.5k/s × 4 KB = 18 MB/s | `attempt_id` | Kafka, then Parquet by day |
| Label ingest | ~50k/day, bursty | `attempt_id` | SQL (dedup on attempt id + type) and lakehouse |
| Training join | Daily | `attempt_id`, as of decision time | Lakehouse |
| Rule backtest | Per request | merchant, time range | Lakehouse scan of the decision log |
| Review queue | ~6,500 cases/day | priority, `sla_deadline` | SQL |

**Why these choices.** The decision log is the most important table: it holds the exact feature
vector the scorer saw, so the training set is a join of decisions with labels, with zero
training-serving skew by construction, and every rule can be backtested on what was actually
known. Entity counters are keyed by entity, not by attempt, so one attempt writes ten
partitions: the stream job partitions by entity hash ([`partitioning`](../partitioning/)), and
a hot entity (one merchant under a card-testing attack) is a hot key handled in 6.1. Labels are
small and correctness-critical (dedup, audit), so they live in SQL first.

---

## 5. High-level design

```mermaid
flowchart LR
    EDGE["Edge limits<br/>per IP, BIN, merchant"] --> PAY["Payment API<br/>see 17"]
    PAY --> SC["Risk scorer<br/>stateless, 100 ms deadline"]
    SC --> HOT[("Hot counters<br/>RAM, windows up to 24 h")]
    SC --> LONG[("Long-window features<br/>SSD KV, 30 days")]
    SC --> RULES["Rules engine<br/>platform and merchant"]
    SC --> MOD["Models<br/>GBDT and sequence model"]
    SC --> POL["Decision policy<br/>expected cost, tiers"]
    SC -->|"decisions with features"| K["Kafka<br/>attempts, decisions"]
    K --> SJ["Stream jobs<br/>long windows, sketches"]
    SJ --> LONG
    POL -->|"review"| RQ["Review queue<br/>SLA before auth expiry"]
    RQ --> LAB[("Labels<br/>disputes, warnings, verdicts")]
    NET["Card networks via PSPs<br/>disputes, early warnings"] --> LAB
    K --> LH[("Lakehouse<br/>decision log")]
    LAB --> TJ["Training join<br/>as of decision time,<br/>maturity, propensities"]
    LH --> TJ
    TJ --> TR["Training and backtests"]
    TR --> REG["Registry<br/>shadow, canary, ramp"]
    REG --> MOD
    K --> MON["Monitoring<br/>PSI, block rates, latency"]
```

- **Edge limits** shed floods before they cost a score: token buckets per IP, BIN and merchant
  ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)) and Count-Min velocity over
  (BIN, merchant) and IP prefixes ([`probabilistic/cms.hpp`](../probabilistic/cms.hpp)), which can
  only over-flag; flagged keys are confirmed against exact counters.
- **Risk scorer** (stateless) runs the idempotency check, the synchronous counter update, the
  feature fetch, rules, models and the decision policy, then logs the decision asynchronously.
- **Hot counters** (RAM) hold windows up to 24 h and are written on the critical path; **long
  windows** (30 days, distinct-count sketches, profiles) are maintained by a stream job a few
  seconds behind.
- **Rules engine** evaluates hard platform rules (block lists, sanctions), merchant rules and
  rules written for a new attack, all versioned and able to run in shadow.
- **Models:** a gradient-boosted tree model on ~300 tabular features (fast, strong on tabular
  data, explainable with TreeSHAP) plus a small sequence model over the customer's and card's last
  transactions; outputs are calibrated probabilities.
- **Decision policy** turns a calibrated $p$ into an action using amount, merchant margin and
  risk tier (6.4) and routes some cases to **review**, where the payment waits as an uncaptured
  authorization.
- **The learning loop** joins the decision log with labels as of decision time, weights young
  rows by label maturity, uses logged propensities for explored rows, trains, backtests and pushes
  models through shadow, canary and ramp.

**Critical path: scoring one attempt**

```mermaid
sequenceDiagram
    participant P as Payment API
    participant S as Risk scorer
    participant H as Hot counters
    participant L as Long-window store
    participant R as Rules and models
    participant K as Decision log
    P->>S: Score att_7, 120 USD, deadline 100 ms
    S->>S: insert-if-absent att_7, else return stored decision
    par fetch in parallel
        S->>H: increment and read 10 entity keys, one pipelined call
    and
        S->>L: multi-get 30-day windows and profiles
    end
    H-->>S: counts including this attempt, 2 ms
    L-->>S: long windows, 6 ms
    S->>R: hard rules, GBDT, sequence model, merchant rules
    R-->>S: p fraud 0.27, rules fired, top reasons
    S->>S: expected-cost policy and risk tier
    S-->>P: REVIEW, score 71, reasons, decision id
    S-)K: decision row: features, versions, propensity
    Note over P,S: the payment is authorized but not captured until a reviewer decides
```

**Latency budget (p99 100 ms):** parse and idempotency check 3 ms · hot counters 5 ms ·
long-window features 15 ms deadline (in parallel with the hot counters) · rules 3 ms · GBDT 1 ms ·
sequence model 8 ms · policy and reasons 2 ms · network and serialization 15 ms · the rest is
slack for tails. Typical total ~30 ms. If the long-window store misses its deadline, the scorer
uses a fallback model trained without those features and marks the decision `degraded`.

**The label loop, weeks later**

```mermaid
sequenceDiagram
    participant Q as Reviewer
    participant N as Network via PSP
    participant I as Label ingest
    participant J as Training join
    participant T as Trainer
    participant G as Registry
    Q->>I: verdict fraud for att_7, hours later
    N->>I: early fraud warning for att_9, day 3
    N->>I: fraud dispute for att_9, day 41
    I->>J: labels with event time and received time
    J->>J: join decision log on attempt id, features as of decision time
    J->>J: rows younger than 60 days get maturity weights
    J->>T: training set, explored rows weighted by 1 over propensity
    T->>T: train, calibrate, backtest on matured months
    T->>G: register v42 for shadow
    G->>G: 7 days shadow, then canary with guardrails, then ramp
```

---

## 6. Deep dives

### 6.1 The online feature store: velocity counters over sliding windows

A card-testing script tries 50 stolen cards from one device in 10 seconds, 5 per second. A rule
"block if more than 5 distinct cards on this device in 10 minutes" fires on attempt 6 (t ≈ 1.2 s)
if the counter includes every attempt up to and including the current one. If the counter is fed
by a stream job 5 s behind, the scorer at time $t$ sees $5(t - 5)$ attempts and the rule fires only
when $t \gt 6$ s, around attempt 31: **25 more card validations** sold to the attacker. Freshness for
short windows is measured in attempts, not seconds.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Query raw events at score time | `COUNT(*) ... WHERE device = ? AND ts > now() - 10 min` on the transactions DB | Exact, simple | Ten aggregate queries per score against an OLTP store; hot keys; slow for 30-day windows | Prototypes |
| Stream job → KV, asynchronous | Keyed state with sliding windows in a stream processor ([`stream_processing/stream.hpp`](../stream_processing/stream.hpp)) | Scales; any aggregate | Seconds of lag; never includes the current attempt | **Long windows (days)** |
| **Synchronous counters in the scoring path** | Increment bucketed counters in a RAM KV and read them back in one pipelined call | Includes the current attempt; millisecond freshness | Only simple aggregates; a write on the critical path that must be idempotent | **Short windows (≤ 24 h)** |
| Nightly batch | Recompute profiles and 90-day features | Cheap; complex features (graphs) | A day stale | Profiles, graph features |

**Choice: the hybrid**, sized by section 2: windows up to 24 h live in RAM (~65 GB) and are
updated synchronously, guarded by the attempt-id idempotency check; 30-day windows (~2 TB) come
from the stream job. Both use **the same feature definitions** compiled to the two paths, and the
decision log records which path and version produced each value.

**Sliding windows, concretely.**

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Exact event list | Keep timestamps per key, evict older than $W$ | Exact | Memory grows with events; an attacked key holds thousands | Tiny windows, low volume |
| **Bucketed (panes)** | A ring of sub-window buckets; the window sums the live ones | Fixed memory per key; mergeable | The window is really $W$ to $W + W/B$ | **Default** |
| Sliding-window counter | Two fixed windows, the previous one weighted by the elapsed fraction (`SlidingWindowCounter` in [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)) | Two numbers per key | Assumes arrivals were uniform in the previous window: wrong exactly during bursts | Edge rate limits |
| Exponentially decayed counter | On each event $c \leftarrow c \cdot e^{-\Delta t/\tau} + 1$: fade the old count by the time $\Delta t$ since the last event, then add 1 (after $\tau$ seconds, 37% of it is left) | One number and a timestamp | Not a hard window; hard to state as a reason code | Model features, not rules |

With 10-s buckets for windows up to a minute, 1-minute buckets up to an hour and 1-hour buckets up
to a day, a "10-minute" count covers between 10 and 11 minutes. That is fine *if* rules, training
backfills and reason texts all use that definition, which is why the definition is code shared by
the hot path, the stream job and the backfill, the pane idea of
[`stream_processing`](../stream_processing/) section 8.

**Distinct counts.** "Distinct cards per device in 24 h" is a *sliding* window, and that rules out
a single HyperLogLog: an HLL register remembers the maximum it has seen and cannot forget a card
whose last use slid out of the window, so the count only grows. Two constructions work:

- **Exact, with timestamps (hot path):** keep each id with its `last_seen` time, updated on every
  attempt; the count over any window $W$ is the number of entries with `last_seen` > now − $W$.
  Rules compare with small thresholds (> 5), so cap the map at the **32 most recently seen** ids
  (evict the oldest `last_seen`). An evicted id is older than the 32 that stay, so a window that still
  contains it contains all of those 32 too, and
  the map reports exactly $\min(32, \text{true distinct count})$ for any window up to 24 h, in
  32 × 12 B ≈ 384 B per key. Past 32 the precise value changes no rule.
- **HLL panes (long windows and large counts):** one HyperLogLog per time pane (hourly for 24 h,
  daily for 30 days), and the window's count is the register-wise max of the live panes; expired
  panes are dropped whole ([`probabilistic/hll.hpp`](../probabilistic/hll.hpp), sparse mode first).
  With $p = 10$ each pane is 1,024 six-bit registers, 768 bytes, standard error
  $1.04/\sqrt{1024} = 0.0325$, or 3.25%, so 30 daily panes are ~23 KB per key; the window spans $W$ to $W$
  plus one pane, the same pane semantics as the counters above. Only the stream-fed long windows,
  and the few hot keys a model wants magnitudes for beyond 32, pay for panes.

**Hot keys and regions.** A merchant under a card-testing attack is one hot entity; a RAM shard
absorbs thousands of increments per second, but the stream job salts the merchant key and merges
partials ([`partitioning/hotkeys.hpp`](../partitioning/hotkeys.hpp)). Across regions, each region
increments its own slot of a grow-only counter and merges the others every second by pointwise
max (`GCounter` in [`replication/crdt.hpp`](../replication/crdt.hpp)): a card attacked in two
regions at once is undercounted by at most the other region's last second, which beats a 70–150 ms
cross-region round trip on every payment.

### 6.2 Point-in-time-correct training data, and the bias of late labels

**Point in time.** Every training row must contain the feature values *the scorer saw* at decision
time $t$, not today's values. For the production model the decision log gives that for free. For
a **new** feature, which the log does not have, you backfill: replay historical attempts in
event-time order through the same feature code (the batch mode of the stream job) and join as of
the decision time, an as-of join (`temporal_join` in [`stream_processing/stream.hpp`](../stream_processing/stream.hpp)):

```math
f_{\text{train}}(e, t) = v_k, \qquad k = \text{the index of the latest } ts_j \text{ with } ts_j \le t - \Delta_{\text{path}}
```

In words: entity $e$ got the values $v_1, v_2, \dots$ at the times $ts_1, ts_2, \dots$; take the last one
the scorer could already have seen ([`29-recommendation-system.md`](29-recommendation-system.md) section
6.3 has a worked example).
$\Delta_{\text{path}} = 0$ for hot-path counters, which *include* the current attempt, and about
10 s for stream-fed windows, which do not. Getting $\Delta$ wrong in either direction is skew.
The classic leaks in fraud: "number of disputes on this card" computed today includes the dispute
of the very attempt being labelled; "account closed for fraud" is set *because* of the label; a
merchant's fraud rate computed over months that include the future. Each makes offline AUC jump
and production quality fall (leakage, the ML repo's
[evals module](https://github.com/aman1117/ml/tree/main/evals) section 12). AUC is the chance that a
random fraud gets a higher score than a random good payment: 0.5 is guessing, 1 is perfect.

**Label delay.** A fraud dispute arrives when the cardholder notices and disputes, commonly weeks
later; card networks allow fraud disputes for months (often around 120 days). Take an
illustrative maturity curve $F(a)$, the share of eventual fraud labels received by age $a$:
40% at 14 days, 75% at 30, 95% at 60, about 100% at 120. A model trained naively on the last 30
days sees on average only 40% of the fraud that is really there. That is the average height of $F$ over
the 30 days, the area under the curve ÷ 30: a triangle up to day 14 (14 × 0.40 / 2 = 2.8) plus a
trapezoid up to day 30 (16 × (0.40 + 0.75) / 2 = 9.2) is 12, and 12 ÷ 30 = 0.40. The missing 60% is
concentrated in the newest rows, which is where this
month's attack lives. The model learns that the newest pattern is safe. For an unlabelled row of
age $a$, the probability that it is fraud is not 0 ($p$ is the share of fraud among all rows):

```math
P(\text{fraud} \mid \text{no label by age } a) = \frac{p\,(1 - F(a))}{1 - p\,F(a)}
```

Count it out for 1,000 payments with 3 frauds at 14 days: 40% of the labels are in, so 1.2 frauds are
known, and 1.8 of the other 998.8 rows are fraud too, 0.18%.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Naive: unlabelled = legitimate | Train on everything up to yesterday | Freshest | Positives undercounted ~2.5x in the last month; learns new attacks are safe | Never |
| Mature labels only | Train on attempts ≥ 60 days old | Labels ~95% complete | Blind to the last two months of attacks | **Main model's training window** |
| Delay-aware weighting | Treat young unlabelled rows as censored: soft labels or weights from $F(a)$, or model the delay jointly (Chapelle, KDD 2014) | Uses recent data without the bias | $F$ differs by merchant, network and attack type; must be estimated and monitored | **Recent rows of the main model** |
| Fast proxy labels | Early fraud warnings (days), reviewer verdicts (hours), merchant-reported fraud, confirmed account takeovers | Fresh | Noisy; biased toward what gets reported | **A fast-adapting component and rules** |

**Choice:** all three of the last rows, with different jobs. The main model trains on matured
data plus delay-weighted recent rows, retrained weekly; a smaller component trained on proxy
labels adapts within days; **rules** cover an attack seen this morning, because a rule ships in
minutes. Evaluation has the same problem: a model's recall measured on last week's attempts is
fiction. Report metrics on windows whose labels are mature, and proxy metrics (early-warning rate,
reviewer precision) for the recent ones.

### 6.3 Feedback loops: blocked transactions never get labels

At the assumed rates the system blocks ~292k attempts a day (146k fraud, 146k legitimate). None
of them ever produces a label: a blocked payment is never charged, so it is never disputed. The
training set therefore contains only what the *previous* model allowed, and its positives are
only the fraud that model *missed* (~49k/day). Three things go wrong:

- **Drop blocked rows:** the region you block is empty in training, so the next model's scores
  there are extrapolation. You also never learn your false-positive rate: a rule that wrongly
  blocks every customer from a newly launched country looks perfect forever.
- **Label blocked rows as fraud:** self-fulfilling. Precision reads 100%, and no model can ever
  learn that a blocked segment was safe.
- **Evaluation breaks:** comparing a new model with the old one, you have no labels for the
  attempts the old one blocked, so you cannot measure what the new one would let through there.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Drop blocked rows | Train on allowed attempts only | Free | Selection bias grows with every model generation | Never alone |
| Label blocked as fraud | Assume the block was right | Free | Self-fulfilling; hides false positives | Never |
| **Exploration band** | In a band just above the threshold (say $p$ under 0.5, amount under \$100), allow with probability ε; log the propensity | Unbiased labels where the decision is uncertain; enables off-policy evaluation | Costs real fraud; propensities must be logged correctly | **Default, small ε** |
| **Challenge as exploration** | Step up with 3-D Secure instead of allowing | A cheaper partial label: legitimate customers mostly pass, fraudsters mostly fail or abandon; liability for authenticated fraud usually shifts to the issuer | Not every flow supports it; challenge outcomes are a different label | **Where 3-D Secure is available** |
| Random holdout | A small random share of traffic is decided by a fixed baseline policy (rules only) | Clean measurement of the model's lift | Pays the baseline's fraud on that share | Long-running evaluation |

**The cost, explicitly.** Suppose 40% of blocks fall in the exploration band (117k/day) and
$\varepsilon$ = 1%: 1,170 attempts/day go through; if 35% are fraud, that is 410 × (\$60 + \$15)
≈ **\$31k/day, ~\$0.9M/month**, about 0.8% of the \$110M monthly fraud loss, to keep the training
data honest. The platform should fund it (reimburse merchants for explored fraud), because the
platform, not the merchant, chose to run the experiment.

**Using the data.** Each explored row carries its propensity $\pi_0(a \mid x)$, the probability with which
the old policy took action $a$. The idea of inverse propensity scoring: an attempt that was let through 1
time in 100 speaks for 100 attempts like it, so count it 100 times. The value of a new policy
$\pi$ is then estimated from the old logs as
$\hat V(\pi) = \frac{1}{n}\sum_i \frac{\mathbb{1}[\pi(x_i) = a_i]}{\pi_0(a_i \mid x_i)} r_i$
(Bottou et al., JMLR 2013), where $r_i$ is what row $i$ earned or lost and $\mathbb{1}[\dots]$ is 1 if
the new policy would have done the same and 0 if not. Training likewise weights explored rows by
$1/\pi_0 = 100$. Weights that
large make estimates noisy: clip them (say at 20) and accept a small bias (the estimate is a little
off-centre but far less scattered), and widen the band
before raising $\varepsilon$. Without logged propensities none of this is possible, which is why
`propensity` is a column in the decision log from day one.

### 6.4 The decision: rules, model, review, thresholds and explanations

**Order of evaluation.** (1) Hard platform rules: block lists, sanctions, impossible values →
block, not overridable. (2) The model's calibrated probability $p$. (3) Merchant rules, which may
tighten anything and loosen only within platform limits. (4) The expected-cost policy chooses the
action. (5) Review admission, subject to queue capacity.

**Thresholds are money.** Take amount $A$, dispute fee $F$ and merchant gross margin $m$, and compare
both mistakes with the right decision. A fraud that is allowed costs the goods, $(1 - m)A$, and the
fee $F$. (The price $A$ goes back to the card holder, but after a block it would never have come in.) A
good payment that is blocked costs the margin $mA$. So allowing costs $p\,((1 - m)A + F)$ on average and
blocking $(1 - p)\,mA$. Block when the first exceeds the second:

```math
p\,\big((1 - m)A + F\big) > (1 - p)\,m A \iff p\,(A + F) > mA \iff p > p^{*} = \frac{mA}{A + F}
```

| Merchant and amount | $mA$ | $p^{\ast}$ |
|---|---|---|
| Retail, \$60, margin 30%, fee \$15 | 18 | 18 / 75 = **0.24** |
| Digital goods, \$60, margin 90% | 54 | 54 / 75 = **0.72** |
| Retail, \$1,000, margin 30% | 300 | 300 / 1,015 = **0.30** |

High-margin merchants should block *less*: a lost sale costs them more and a stolen copy costs them
little. (The common shortcut counts the whole price as lost and gets 0.19, 0.42 and 0.23. It blocks
too much, most of all for digital goods.
[Expected loss](https://github.com/aman1117/math/blob/main/decisions/README.md#expected-loss) works the
first two rows through.) The rule only works with
**calibrated** probabilities, so calibration per merchant segment is monitored like latency (the
ML repo's [evals module](https://github.com/aman1117/ml/tree/main/evals) section 10). A
**challenge** fits between the two: with legitimate abandonment $c$ (say 10%) and liability for
authenticated fraud shifted to the issuer, challenging costs about $(1 - p) \cdot c \cdot mA$, so where
3-D Secure is available it beats blocking across the middle band; blocks remain for very high $p$
and for flows that cannot be challenged (recurring charges, payouts).

**Review is cheap per case but capacity-bound.** A reviewer at an assumed ~\$31/hour fully loaded
costs ~\$1.55 per 3-minute case, far less than either error on a \$500 payment, but there are
~6,500 slots a day and the customer is waiting for the goods. Route to review only when $p$ is in a
middle band, the amount is high and the merchant captures later (the payment waits as an
uncaptured authorization in [`17-payment-system.md`](17-payment-system.md), which expires in about
seven days). Size the band from capacity: when the queue grows, narrow the band, the admission
control of [`reliability`](../reliability/) section 6 applied to people. Double-review 5% of cases
to measure reviewer agreement; reviewer verdicts are fast labels, but only for the band.

**Rules as a product.** Rules are expressions over the same features as the model
(`block if device_card_count_24h > 5 and amount > 200`), compiled, versioned, owned and given an
expiry. A new rule runs in shadow first (evaluated and logged as "would block", no effect), is
backtested on the decision log over matured months, then ramps behind a flag with a kill switch
and last-known-good config ([`architecture/feature_flags.hpp`](../architecture/feature_flags.hpp)).
Without expiry, rule sets grow into thousands of overlapping rules nobody dares delete; retire a
rule when the model already covers it at the same precision.

**Explanations.** Rules explain themselves. For the tree model, TreeSHAP gives per-feature
attributions that sum to the model's log-odds output minus a baseline (Lundberg et al., 2020).
Its cost is $O(T L D^2)$ for $T$ trees with $L$ leaves and depth $D$: 500 × 256 × 8² = 8.2 × 10⁶
operations, several ms on a core,
so compute it online only for non-allow decisions (~0.5% of attempts, ~23/s at peak) and on
demand otherwise. Map the top attributions to ~30 stable reason families with fixed text ("card
count on this device is unusually high"). Merchants and reviewers see reasons; the cardholder sees
a generic decline, because exact reasons and thresholds are a manual for the attacker.

### 6.5 Failure policy, shadow rollout and drift

**When the scorer is down.** A 10-minute outage at peak covers 4.5k/s × 600 s = **2.7M attempts**
(\$162M of payments). Fail closed declines nearly all of it, almost all legitimate. Fail open lets
through the fraud the system would have blocked: 0.3% × 2.7M = 8,100 fraud attempts, 75% of them
normally blocked, so ~6,075 × \$75 ≈ **\$456k**, and far more if the attacker *caused* the outage
to get exactly that. Neither extreme is a policy; the answer is per tier.

| Tier | Examples | On scorer failure |
|---|---|---|
| T0: irreversible or money out | Payouts, instant transfers, gift cards and crypto merchants, first payment from a brand-new account above \$500 | **Fail closed**: hold and queue; money out can wait minutes |
| T1: default card payments | Most checkouts | **Fail to the degraded scorer**: in-process rules, the last loaded model, local counters; decisions marked `degraded` |
| T2: low risk | Small recurring charges, returning customers with long clean history | **Fail open** with local velocity limits |

The tier comes from merchant configuration and amount, never from anything the attacker controls,
and degraded mode *tightens* edge limits, because an outage is also an invitation. The degraded
scorer embodies the bounded-staleness rule of [`security/degraded.hpp`](../security/degraded.hpp):
cached rules and models are trusted up to TTL plus a stale window, after which T1 falls back to
T0 behaviour; that file also shows the price, a revoked rule honoured until the cache expires.

**Shadow, canary, ramp.** A new model or rule goes through:

1. **Backtest** on matured months: recall at a fixed block rate, calibration, block-rate change
   per merchant.
2. **Shadow** for about a week: score live traffic with no effect, log would-be actions, compare
   block sets and latency. Shadow measures what the new model would *add* to the blocks (those
   attempts are allowed by the old model and get labels later), but not what it would *release*
   among the old model's blocks: that needs the exploration data of 6.3.
3. **Canary** on a small share of traffic with guardrails: block rate per merchant within ±20%,
   authorization rate, early-warning rate, review volume, latency; sequential tests from
   [`observability/experiments.hpp`](../observability/experiments.hpp) so daily peeking does not
   manufacture a false win.
4. **Ramp**, keeping a permanent holdout, because the final verdict on fraud caught only arrives
   when labels mature, ~60 days later.

**Drift, and an adversary who reads your decisions.** Monitor the population stability index of
the score and of key features per segment:

```math
\text{PSI} = \sum_i (a_i - e_i)\,\ln\frac{a_i}{e_i}
```

over score deciles, with the common rule of thumb of 0.1 (investigate) and 0.25 (act). Here $a_i$ is the
share of attempts in bin $i$ now and $e_i$ the share in the reference period; 0 means nothing moved. Two
bins that go from 50/50 to 60/40 give 0.1 × ln 1.2 − 0.1 × ln 0.8 = 0.04. (Put a small floor such as 0.01%
under every share: an empty bin would make the logarithm infinite.) Per
segment matters: a global PSI is diluted by a merchant-level attack that moves one merchant's
block rate from 0.5% to 5%. Attackers probe thresholds with small amounts and move to new BIN
ranges and merchants within days, so the fast signals are block-rate anomalies per merchant, BIN
and country, early-warning rates and reviewer precision; matured precision and recall arrive
weekly, two months late. Rules ship in minutes, the fast model in days, the main model weekly:
three speeds for one adversary.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x volume (45k scores/s peak) | 650 GB of hot counters, 20 TB of long windows, 1.35M counter updates/s | More shards by entity hash; per-score compute stays small; a RAM cache in front of the SSD store for hot entities |
| Card-testing floods at 100x | The scorer spends its capacity on junk | Edge token buckets and Count-Min velocity before scoring; a cheap pre-score rule tier; load shedding that drops exploration and T2 model work first, never T0 decisions ([`reliability`](../reliability/) section 6) |
| 1M merchants writing rules | Evaluating every rule on every attempt | Index rules by merchant and compile per merchant; caps on rule count and complexity; per-merchant evaluation budgets |
| Fraud rings sharing devices, addresses and bank accounts | Per-entity counters miss collusion across accounts | Batch graph features: connected components over shared identifiers, refreshed daily ([`stream_processing/mapreduce.hpp`](../stream_processing/mapreduce.hpp) for the iterative join), served as profile features; real-time graph traversal only if a measured gap justifies it |
| Large merchants want their own model | A global model under-fits their customers | Global model with merchant features; a merchant-specific model only when its label volume supports one (roughly a thousand fraud labels a month or more) |
| Multi-region and data residency | Counters span regions; EU data must stay in the EU | Region-local scoring with CRDT counter merges (6.1); models replicated read-only; training on regional data, or on features that may leave the region ([`architecture`](../architecture/) section 11) |

The decision that ages worst is **a feature set that only exists in the online store**: a feature
without a batch definition cannot be backfilled, so every new model waits 120 days for history.
Define features once, compile them to the hot path, the stream job and the backfill, and keep
the event log long enough to replay.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | Impact |
|---|---|---|---|
| Scorer unavailable | Health checks, caller error rate | Callers apply the tier policy (6.5); in-process degraded scorer for T1 | Degraded decisions, T0 holds |
| Hot-counter shard lost | Replica health | Fail over to a replica; seconds of lost increments under-count velocity, so degraded mode tightens limits | Brief blind spot for bursts |
| Long-window store slow | Per-call deadline | Fallback model trained without long-window features, marked `degraded` | Slightly worse ranking |
| Stream job lagging | Watermark (the time up to which events are complete) vs wall clock | Long windows go stale (alert); short-window rules still see everything | Little, for minutes |
| Bad model release | Canary guardrails, block-rate anomaly per merchant | Previous model stays loaded; rollback is a flag flip | Contained to the canary |
| Bad rule (blocks a whole country) | Block-rate spike per segment | Kill switch; rules ship through shadow and ramp | Minutes of false declines |
| Retry storm | Idempotency hits | Attempt-id dedup stops double counting | None |
| Label pipeline duplicates or drops labels | Label volume per source vs baseline, dedup on (attempt id, type) | Training refuses partitions with abnormal label rates | Training paused, not poisoned |
| Review backlog | Queue age vs authorization expiry | Narrow the review band; auto-decide by policy before expiry | Some sales decided without review |
| Attack-induced overload | Edge rates, scorer saturation | Shed exploration and T2 model work first; T0 never sheds to allow | Slower scoring under attack |

The property to say out loud: **every attempt gets a decision, the failure mode of each tier was
chosen in advance, and the attacker cannot pick the tier.**

---

## 9. Security, privacy and abuse

- **Probing the model.** Attackers iterate with small amounts to learn the boundary. The
  cardholder sees a generic decline; merchants see coarse risk levels and reason families, not
  thresholds or raw probabilities; repeated declines on one device or BIN feed velocity features
  themselves.
- **Label poisoning.** "Friendly fraud" (a real customer disputing a purchase as fraud) makes
  noisy positives; aged "clean" accounts are bought to look trustworthy. Weight label sources by
  reliability, use dispute outcomes where available, and do not let any single merchant's reports
  move the global model.
- **Insiders.** Reviewers can release money and allow-list customers: every review action and
  rule change is written to a tamper-evident audit log (the hash chain of
  [`security/audit_log.hpp`](../security/audit_log.hpp)), allow-listing needs two people, and the
  review tool shows the minimum personal data needed.
- **Privacy.** Identifiers are keyed hashes (HMAC with a managed key) so features join without
  being reversible; the card fingerprint comes from the vault of
  [`17-payment-system.md`](17-payment-system.md), never the card number. Fraud prevention is
  generally a recognised basis for processing personal data, but retention must still be bounded
  and justified ([`security`](../security/) section 17). In the EU, the GDPR gives people rights
  around decisions based solely on automated processing with significant effects, one more reason
  the review path and meaningful reasons exist.
- **Fairness.** No protected attributes as features; audit block rates for proxies (postal code,
  name-derived features, device price) per segment.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Scoring latency | p99 < 100 ms |
| Degraded decisions | < 0.1% of attempts |
| Hot-counter freshness | Includes the current attempt, 100% (checked by synthetic attempts) |
| Long-window lag | p99 < 10 s |
| Feature skew (logged vs recomputed) | < 0.1% mismatch per feature on a 1% sample |
| Calibration (predicted vs matured fraud rate per decile and segment) | Within 10% relative |
| Block rate per merchant | Within the merchant's own baseline band; anomaly alerts |
| Score PSI per segment | < 0.1 daily; page above 0.25 |
| Review SLA | 95% resolved within 24 h, 100% before authorization expiry |
| Label pipeline | Daily volume per source within baseline, dedup rate stable |

Dashboards: decision mix (allow, block, review, challenge) per merchant and country; fraud caught
and false-positive volume at maturity; early-warning rate; exploration volume and cost;
reviewer agreement; per-stage latency and fallback rates. Model experiments use the statistics in
[`observability/experiments.hpp`](../observability/experiments.hpp) (sample-ratio mismatch checks,
sequential boundaries) and the platform in
[`30-experimentation-platform.md`](30-experimentation-platform.md); the error bars on a fraud
recall measured from a few thousand matured positives are the subject of the ML repo's
[evals module](https://github.com/aman1117/ml/tree/main/evals) section 6.

---

## 11. Cost

Canonical prices from [`README.md`](README.md) section 5.4: a 4 vCPU / 16 GiB VM at ~\$140/month,
RAM at \$10/GB-month, object storage at \$0.023/GB-month, cross-AZ transfer at \$0.02/GB.
**Deviations, stated:** SSD-backed KV nodes at \$1,000/month (an assumption, as in
[`37-ad-serving.md`](37-ad-serving.md)); GPUs at \$2.50/hour (no canonical price); reviewers at
~\$5,000/month fully loaded (an assumption that varies several-fold by country).

| Item | Arithmetic | \$/month |
|---|---|---|
| Risk scorers | 13.5k/s ÷ (500 scores/s per 4-vCPU VM at ~8 ms CPU each × 0.6) = 45, + N+2 per zone ≈ 51 VMs × \$140 | 7,140 |
| Hot counters | 65 GB × 3 replicas, ops-bound at 405k updates/s: 18 nodes × ~13 GB × \$10 | 2,340 |
| Long-window store | 2 TB × 3 replicas = 6 TB on 6 SSD nodes × \$1,000 | 6,000 |
| Stream jobs, brokers | 8 + 6 VMs × \$140, plus 15.6 TB/month of cross-AZ replication × \$0.02/GB | 2,270 |
| Decision log | 95 TB/year × 2 years = 190 TB × 1,000 × \$0.023 | 4,370 |
| Training and backtests | 40 VMs × \$140 + 4 GPUs × \$2.50 × 730 h | 12,900 |
| **Infrastructure** | | **≈ \$35k** |
| Reviewers | ~60 × \$5,000 | 300,000 |
| Exploration losses (6.3) | \$31k/day × 30 | ~920,000 |
| Fraud that gets through (borne mostly by merchants) | \$3.7M/day × 30 | ~110,000,000 |

Infrastructure is a rounding error: \$35k against \$110M of fraud and ~\$260M/month of good
payments declined (\$8.8M/day of sales volume; ~\$79M/month of lost merchant margin at 30%).
**The levers are decisions, not machines:**

1. **Precision at the same recall.** Raising block precision from 50% to 60% cuts false
   positives from 146k to $146\text{k} \times 0.4 / 0.6 \approx 97\text{k}$ a day: ~49k more good
   customers served, **~\$2.9M/day** of sales and ~\$0.9M/day of merchant margin at 30%: one
   day of that margin is more than two years of this infrastructure bill.
2. **Per-merchant thresholds** from the expected-cost rule (6.4) instead of one global cut.
3. **Challenge instead of block** in the middle band where 3-D Secure is available.
4. **Review capacity** where it pays: high amounts, delayed capture.
5. On infrastructure, the only noticeable lever is decision-log retention.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | A classifier behind an API, block above 0.5 | Actions (allow, block, review, challenge), latency budget inside the payment path, rules plus model | Asks who bears each error; sets thresholds from expected cost per merchant; treats exploration and review capacity as budgets |
| Data & storage | A features table recomputed nightly | Online feature store with streaming windows, decision log, labels table | Hot/long split sized from state arithmetic; the decision log (features, versions, propensities) as the training set and audit trail; one feature definition compiled to three paths |
| Scaling | Bigger model servers | Partition counters by entity, hot keys, edge limits before scoring | Shed by tier under attack; graph features in batch; region-local counters with CRDT merges instead of cross-region calls |
| Failure handling | Fail open | Fallback model, deadlines | Per-tier fail-open/closed chosen in advance, never attacker-selectable; degraded mode tightens limits; training refuses abnormal label partitions |
| Cost / operability | Server count | Infra bill, reviewer count | Infra is ~\$35k against \$110M of fraud and \$260M of falsely declined sales (~\$79M of lost margin) a month; precision and thresholds are the levers |
| Evolution | Retrain monthly | Weekly retraining, shadow mode | Three speeds (rules minutes, fast model days, main model weekly with maturity weighting); exploration data to escape the feedback loop |

**Principal-only insights**

1. **The decision log is the product.** Features, model and rule versions, propensities and
   reasons written at decision time make training skew-free, rules backtestable, exploration
   usable and every merchant question answerable. Anything you forget to log costs ~120 days of
   history before a model can use it.
2. **Thresholds are a P&L decision, owned by product and risk, not by the model team.**
   $p^{\ast} = mA/(A + F)$ moves with margin and amount; calibration is therefore an SLO, and ten
   points of precision (50% → 60%) are worth \$2.9M/day of good sales (~\$0.9M/day of margin) here.
3. **Time is the enemy twice.** Features seconds late miss bursts, labels weeks late bias
   training toward "new attacks are safe". The answer is architectural: synchronous short
   windows, maturity-aware training, and a three-speed defence.
4. **Pay for unbiased data on purpose.** Without exploration or holdouts the system grades its own
   homework; ~\$0.9M/month (under 1% of losses), funded by the platform, buys the only data that
   can show a block was wrong.
5. **Do not build** a deep sequence model before the decision log and feature definitions are
   right, per-merchant models before the labels exist to train them, or a real-time graph
   database on the payment path before batch graph features have shown a gap.

---

## 13. Common mistakes and red flags

- Accuracy or AUC as the goal, with a fixed 0.5 threshold and no cost of a false decline. (Saying "fine"
  to every payment is 99.7% accurate and stops no fraud.)
- Features computed by a separate batch job with "latest value" joins: leakage and skew.
- Velocity features fed only by a stream job that excludes the current attempt.
- Training on the last 30 days as if unlabelled meant legitimate.
- Labelling blocked transactions as fraud, or ignoring that they have no labels.
- Counters incremented twice on retries.
- Fail open (or fail closed) for everything; a fallback the attacker can trigger.
- Exposing scores and exact reasons to the end customer.
- Rules without owners, expiry or backtests.
- Shipping a model on offline metrics measured on immature labels.

---

## 14. Follow-up questions

1. Why not just train on the most recent 30 days of data?
   <details><summary>Answer</summary>

   Labels are late: with the illustrative maturity curve only ~40% of the fraud in that window has
   been disputed yet, and the missing part is concentrated in the newest rows, so the model learns
   that this month's attack pattern is safe. Train the main model on matured data plus
   delay-weighted recent rows, adapt fast with proxy labels (early fraud warnings, reviewer
   verdicts), and cover brand-new attacks with rules.

   </details>

2. The payment API retries a score call after a timeout. What can go wrong?
   <details><summary>Answer</summary>

   The velocity counters can be incremented twice, so a customer's retry looks like an attack and
   the second call may block a payment the first allowed. Key both the decision and the counter
   increments on `attempt_id` with an insert-if-absent: a retry returns the stored decision and
   touches no counter ([`api_design/idempotency.hpp`](../api_design/idempotency.hpp)).

   </details>

3. A new model has better offline AUC, but in shadow it would triple the block rate at one large merchant. What now?
   <details><summary>Answer</summary>

   Do not ship it globally. Check feature skew for that merchant (a new client SDK version changing
   device ids is a classic), calibration on its segment (a global AUC gain can hide a segment-level
   probability shift), and whether the extra blocks fall in a region with no labels (the old model
   blocked it). Fix the feature or calibration, or apply a per-merchant threshold, then re-shadow.

   </details>

4. How do you evaluate a model that would release transactions the current model blocks?
   <details><summary>Answer</summary>

   You need labels where the current model blocks: the exploration band (allowed with logged
   propensity) or challenge outcomes, plus a random holdout. Estimate the new policy's loss with
   inverse propensity scoring on those rows, clip large weights, and report the confidence
   interval: with $\varepsilon$ = 1% the estimate is noisy, so the ramp is gradual and watched.

   </details>

5. A card-testing attack starts on one merchant at 500 attempts per second. What stops it?
   <details><summary>Answer</summary>

   Edge token buckets per IP, BIN and merchant and Count-Min velocity on (BIN, merchant) shed most
   of it before scoring; synchronous device and IP counters catch the rest within a few attempts,
   because they include the current attempt. Pattern features (many small authorizations, many
   distinct cards per device) feed the model, and a rule written for the attack ships in minutes
   through shadow. Load shedding protects T0 scoring capacity throughout.

   </details>

6. A merchant asks why a specific order was blocked.
   <details><summary>Answer</summary>

   The decision log has the exact features, model and rules versions, rules fired and the TreeSHAP
   attributions for that decision, so the answer is reproducible months later. The merchant sees
   reason families ("unusually many cards on this device in 24 hours") and the risk level; exact
   thresholds stay internal. If the merchant knows the customer, an allow-list entry (with audit)
   fixes the next order.

   </details>

7. Scoring p99 jumps from 60 ms to 250 ms. How do you debug it?
   <details><summary>Answer</summary>

   Look at per-stage latency: the long-window store (compaction, a hot entity, cache misses after
   a deploy), the hot-counter shard holding an attacked merchant, the sequence model (batch sizes,
   CPU throttling), or the scorer itself (GC, a rule with a pathological expression). Check the
   fallback rate: if deadlines are working, p99 should be capped and `degraded` should rise
   instead, so a 250 ms p99 also means a deadline is not enforced somewhere.

   </details>

8. How do you choose what goes to manual review?
   <details><summary>Answer</summary>

   Review is cheap per case (~\$1.55 at the assumed rates) but capacity-bound (~6,500 cases a day)
   and slow, so route only middle-band probabilities on high amounts where capture can wait. Size
   the band from capacity and queue age (narrow it when the queue grows), order by authorization
   expiry and amount, and double-review a sample to measure reviewer accuracy.

   </details>

9. Fail open or fail closed?
   <details><summary>Answer</summary>

   Per tier, decided in advance. A 10-minute outage at peak is 2.7M attempts: failing closed
   declines ~\$162M of mostly good payments, failing open lets through ~\$456k of fraud the system
   would have blocked. So money-out and irreversible flows fail closed (hold), default payments
   fail to an in-process degraded scorer, and low-risk flows fail open with local limits; the tier
   comes from merchant configuration and amount, never from the request.

   </details>

10. How do you add a new feature and prove it helps?
    <details><summary>Answer</summary>

    Write the definition once, backfill it with an as-of join over the event log (respecting the
    path's lag), train with and without it on matured months and compare recall at a fixed block
    rate with error bars, then shadow it online to check skew between the backfilled and live
    values, and canary with guardrails. A feature that only helps offline is usually leakage.

    </details>

### Variants to practice

1. **Score logins for account takeover instead of payments (an Uber- or marketplace-style account platform).**

   <details><summary>What changes</summary>

   Volume rises and the budget tightens: logins are often an order of magnitude more frequent
   than payments (assume 650M a day, ~7.5k/s average) and must decide in tens of milliseconds.
   The decision that flips is the action set: step-up authentication is a cheap challenge, so the
   challenge band widens and blocking becomes rare. Per-account velocity is useless against
   credential stuffing (one try per account from thousands of IPs), so the features move to
   site-wide failure ratios, breached-password checks and device reputation, the layered defences
   simulated in [`security/abuse.hpp`](../security/abuse.hpp). Labels come from confirmed takeovers
   and password resets within days, so label delay shrinks.

   </details>

2. **The payments are instant and irrevocable (real-time account-to-account transfers), and the main threat is scams that trick the payer into authorizing the transfer.**

   <details><summary>What changes</summary>

   There are no chargebacks, so labels come only from victim reports, which are late and
   under-reported, and the feedback loop of 6.3 gets worse. The suspicious party is often the
   payee (a mule account), so features shift to the receiving side: distinct payers per payee in
   24 hours (an account receiving from 40 strangers in a day stands out against a typical one or
   two), payee account age, first-time payee for this payer, with HyperLogLog distinct counts
   kept as hourly panes and merged over the 24 h window (a single HLL cannot expire a payer, 6.1)
   from [`probabilistic`](../probabilistic/). The decision flips from "block or allow now" to
   holds, delays and warnings for new payees above a threshold, because nothing can be reversed.
   Where regulation makes the payment provider reimburse scam victims (the UK introduced mandatory
   reimbursement in 2024), the provider now bears $A$ itself and the expected-cost threshold moves
   accordingly.

   </details>

3. **Score marketplace payouts to sellers and drivers, where the threat is collusion rings sharing devices and bank accounts.**

   <details><summary>What changes</summary>

   Money is leaving, so the default flips to fail closed: a payout can wait minutes or hours
   without hurting anyone, which also removes the 100 ms constraint. That latitude buys batch
   graph features: connected components over accounts linked by shared devices, bank accounts and
   addresses (say 100M accounts and 300M identifier edges), recomputed with iterative joins in the
   MapReduce style of [`stream_processing`](../stream_processing/) and served as profile features.
   Labels come from internal investigations within days, and the review queue becomes an
   investigation workflow over whole rings rather than single transactions.

   </details>

4. **You are the card issuer, scoring inside the authorization message itself, with about 10 ms for the whole decision.**

   <details><summary>What changes</summary>

   The latency budget drops tenfold, so no network hop survives: no SSD feature store, no remote
   counters. The decision that flips is placement: route every authorization for a card to the
   partition that owns that card's state (hash of the card id), so counters and profiles are local
   memory reads, the ownership pattern of [`partitioning`](../partitioning/). The issuer sees each
   card across all merchants, which makes per-card sequence features strong, while cross-card
   features (merchant- and device-level) arrive asynchronously from a stream. Models shrink to what
   evaluates in about a millisecond, and the fallback when a partition is unavailable is a
   static rule set agreed with the card network's stand-in processing.

   </details>

---

## 15. Real-world references

- **Stripe.** Stripe's Radar documentation (risk scores and levels, rules, manual reviews, early
  fraud warnings, Radar for Fraud Teams); Stripe's guide *A primer on machine learning for fraud
  detection* (training on network-wide data, evaluating with allowed-through samples); Michael
  Manapat, *Counterfactual evaluation of machine learning models*, PyData Seattle 2015 (letting a
  small random fraction of would-be-blocked charges through and using propensity weights).
- **Uber.** *Meet Michelangelo: Uber's Machine Learning Platform*, Uber Engineering, 2017 (shared
  online and offline feature store); *Project RADAR: Intelligent Early Fraud Detection System with
  Humans in the Loop*, Uber Engineering, 2022 (early detection with analysts in the loop, rules
  generated from detected patterns).
- **Airbnb.** *Fighting Financial Fraud with Targeted Friction*, Airbnb Engineering and Data
  Science, 2018 (choosing friction such as verification by expected cost instead of blocking).
- **Label delay and feedback.** Dal Pozzolo et al., *Credit Card Fraud Detection: A Realistic
  Modeling and a Novel Learning Strategy*, IEEE Transactions on Neural Networks and Learning
  Systems, 2018 (verification latency, investigator feedback vs delayed labels); Chapelle,
  *Modeling Delayed Feedback in Display Advertising*, KDD 2014 (the same censoring problem with
  conversions).
- **Counterfactual evaluation.** Bottou et al., *Counterfactual Reasoning and Learning Systems:
  The Example of Computational Advertising*, JMLR 2013 (propensity logging, importance weighting,
  why you must randomize a little).
- **Explanations.** Lundberg and Lee, *A Unified Approach to Interpreting Model Predictions*
  (SHAP), NeurIPS 2017; Lundberg et al., *From local explanations to global understanding with
  explainable AI for trees* (TreeSHAP), Nature Machine Intelligence, 2020.
- **ML systems.** Sculley et al., *Hidden Technical Debt in Machine Learning Systems*, NeurIPS
  2015 (feedback loops, undeclared consumers); Zinkevich, *Rules of Machine Learning*, Google
  (log features at serving time, training-serving skew).
- **Card networks.** EMVCo's 3-D Secure specification (cardholder authentication; authenticated
  transactions generally shift fraud liability to the issuer); issuer fraud reporting (Visa TC40,
  Mastercard SAFE) behind early fraud warnings; network dispute rules with fraud dispute windows
  commonly around 120 days.
- **Companion code:** [`stream_processing`](../stream_processing/) (`SlidingWindows`,
  `temporal_join`, MapReduce), [`probabilistic`](../probabilistic/) (Count-Min velocity,
  HyperLogLog distinct counts), [`security`](../security/) (`degraded.hpp` fail-open/closed,
  `audit_log.hpp`, `abuse.hpp`), [`reliability`](../reliability/) (`rate_limiters.hpp`,
  deadlines and load shedding), [`replication`](../replication/) (`GCounter`),
  [`observability`](../observability/) (`experiments.cpp`); the ML repo's
  [evals module](https://github.com/aman1117/ml/tree/main/evals) (calibration, leakage, error bars).

Related designs: [`17-payment-system.md`](17-payment-system.md) (the payment path this scorer
sits in, uncaptured authorizations for review), [`37-ad-serving.md`](37-ad-serving.md) (invalid
traffic and the same delayed-label and calibration problems), [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md)
(streaming velocity and invalid-click filtering), [`02-rate-limiter.md`](02-rate-limiter.md)
(the edge limits), [`30-experimentation-platform.md`](30-experimentation-platform.md) (shadow,
canary and experiment statistics).
