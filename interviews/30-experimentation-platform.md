# Design an A/B testing / experimentation platform

> **Asked at:** Microsoft (ExP), Google, Meta, Netflix, Amazon, LinkedIn, Uber, Airbnb, Booking.com, Spotify, DoorDash, and experimentation vendors (Optimizely/Statsig/Eppo-like) · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`observability`](../observability/), [`stream_processing`](../stream_processing/), [`messaging`](../messaging/), [`probabilistic`](../probabilistic/), [`caching`](../caching/), [`partitioning`](../partitioning/), [`reliability`](../reliability/), [`api_design`](../api_design/), [`estimation`](../estimation/)
> **Prerequisite reading:** [`observability` section 16](../observability/README.md#16-experiments-measuring-the-effect-of-a-change) (SRM, peeking and CUPED, each simulated in [`observability/experiments.hpp`](../observability/experiments.hpp)); [`stream_processing`](../stream_processing/) sections 7–12 (event time, windows, watermarks, exactly-once state); the HyperLogLog section of [`probabilistic`](../probabilistic/) (and why it is the wrong tool for SRM); the companion ML repo's [evals module](https://github.com/aman1117/ml/tree/main/evals) sections 6–7 (bootstrap, clustered standard errors, paired tests, sample size, many comparisons)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Most candidates design this as "a feature-flag service plus a dashboard". The infrastructure is
the easy part: assignment is a hash, metrics are a daily join. The hard part is that the platform's
output is a **decision**, and a decision is only as good as the statistics and the data behind it:
a 0.5% imbalance in exposure logging, a ratio metric with the wrong variance, a product manager
checking the dashboard every morning, or a marketplace where treatment riders steal control
riders' drivers can each turn a loss into a "significant win". A great answer designs the
pipeline so those failures are detected automatically, and sizes the system in **users per
experiment**, the platform's scarcest resource.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: users, surfaces (server, mobile, web), concurrent experiments, decision latency, marketplace or not | You ask who decides what with the results |
| 5–10 | Estimates: assignments/s, exposures/s, events/s, users needed per experiment, concurrent capacity | Power math turns into layer design |
| 10–15 | API (experiment config, SDK, exposures, scorecard), data model (config, exposures, metrics, sufficient statistics) | Local evaluation, versioned config, idempotent logs |
| 15–22 | High-level design: control plane, SDKs, exposure and event logs, NRT guardrails, batch metrics, stats service | Assignment off the network path; batch for decisions, streaming for safety |
| 22–40 | Deep dives: assignment and layers, exposure and SRM, metric pipeline, statistics (delta, CUPED, sequential), guardrails and interference | Correctness of the statistics, with numbers |
| 40–45 | Failures, A/A tests, cost of a bad experiment, evolution | Trust as the product; what not to build |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Who uses it: engineers shipping features, data scientists, product leads? | Self-serve for thousands of engineers needs guard-railed defaults; a few experts can handle raw tools |
| Which surfaces: backend services, mobile apps, web? | Mobile clients cache config and log late; server SDKs see every request |
| How many concurrent experiments, how many users? | Users per experiment for adequate power, divided into the user base, gives the layer design |
| What is the randomization unit: user, device, session, city-hour? | Logged-out traffic, shared devices and marketplaces break user-level randomization |
| How fast must harm be detected? | "Within an hour" needs a streaming guardrail path; decision metrics can be daily |

**Why split users at random?** Say 400 of your 1,000 users are heavy users. A fair coin puts 200 ± 10
of them in each group, and it balances everything else the same way: country, device, even things
nobody measured. The change is then the only systematic difference between the groups, so a gap
larger than luck explains was caused by it.

**Functional requirements**

1. Define experiments: variants, allocation, targeting, layer, primary/secondary/guardrail metrics,
   planned duration; ramp allocation up and down; stop.
2. Deterministic, sticky assignment in server and client SDKs without a network call.
3. Exposure logging at the point where the experience diverges.
4. A metric catalog: metrics defined once (counts, sums, ratios, percentiles, per-user), reused.
5. Scorecards: per metric, effect with confidence interval and p-value, variance-reduced, with
   SRM and data-quality checks first; segment breakdowns.
6. Guardrails with near-real-time detection and automatic stop for severe harm.
7. Designs beyond user A/B: holdouts, switchbacks, cluster randomization.

**Non-functional requirements**

| Property | Target | Why |
|---|---|---|
| Assignment latency | < 10 µs in process; zero network calls on the request path | Called hundreds of times per page |
| Assignment availability | Never fails the request: unknown or stale config → control | An experiment must not cause an outage |
| Config propagation | p99 < 60 s to servers; next app start for clients | Auto-stop must take effect quickly |
| Exposure completeness | > 99.9% delivered, **equal loss rates across variants** | Unequal loss is SRM, which invalidates results |
| Scorecard freshness | Daily by 09:00 for yesterday; guardrails within 15 min | Decisions are daily; harm is urgent |
| Statistical validity | False positive rate ≤ α (5%) per pre-declared metric, also under monitoring | The platform's product is trust |

**Out of scope (say it):** the feature-flag UI polish, causal ML for heterogeneous effects (mention),
general BI dashboards, the product event pipeline itself (assume it exists and you consume it).

---

## 2. Back-of-the-envelope estimates

**Assumptions:** 200M DAU; 2,000 concurrent experiments in 20 layers (a user is in at most one
experiment per layer, ~15 on average); ~100 flag evaluations per user per day; 200 product events
per user per day; peak/average = 3.

**Assignment and exposures**

```math
\frac{200\text{M} \times 100}{86{,}400} = \frac{2\times10^{10}}{86{,}400} \approx 231\text{k evaluations/s avg};\quad \times 3 \approx 694\text{k/s peak}
```

- As a remote service that would be ~700k RPCs/s on the critical path of every product, each
  adding a network hop and a failure mode. In-process hashing costs ~1 µs: **evaluate locally**.
- Exposures, deduplicated per (user, experiment, day) in the SDK: 200M × 15 = 3B/day = **35k/s
  average, ~104k/s peak**; at 120 B each, 360 GB/day. Undeduplicated, 2 × 10¹⁰/day.
- Config: 2,000 experiments × ~1 KB = 2 MB of JSON; a mobile slice of ~500 experiments is ~500 KB,
  ~75 KB gzipped. 200M users × 2 app starts × 75 KB = 30 TB/day if fetched unconditionally; with
  ETags most fetches are `304 Not Modified`.

**Metric events:** 200M × 200 = 4 × 10¹⁰ events/day = **463k/s average, 1.39M/s peak**; at 300 B,
12 TB/day raw, ~2.4 TB/day compressed columnar.

**Users needed per experiment.** Two random groups differ a little even when the change does nothing,
so ask for enough users to make that luck small next to the effect. Let $\sigma^2$ be the variance
of the metric between users and $\delta$ the smallest effect worth finding. The difference between
two averages of $n$ users has standard error $\sqrt{2\sigma^2/n}$, and $\delta$ must be
1.96 + 0.84 = 2.8 of those: 1.96 so that luck passes for an effect only $\alpha$ = 5% of the time
(both directions together: a two-sided test), 0.84 more so that a real effect is found
$1 - \beta$ = 80% of the time (the power). Solved for $n$, the users per arm:

```math
n = \frac{2\,(z_{1-\alpha/2} + z_{1-\beta})^2\,\sigma^2}{\delta^2} = \frac{2\,(1.96 + 0.84)^2\,\sigma^2}{\delta^2} \approx \frac{15.7\,\sigma^2}{\delta^2}
```

A conversion is 1 with probability $p$ and 0 otherwise, so its variance is $p(1-p)$. Conversion rate 5%
($\sigma^2 = 0.05 \times 0.95 = 0.0475$), minimum detectable effect (MDE) 1% relative (1% of 5%:
$\delta = 0.0005$):

```math
n = \frac{15.7 \times 0.0475}{(0.0005)^2} = \frac{0.746}{2.5\times10^{-7}} \approx 3.0\text{M users per arm}
```

With CUPED at a pre-period correlation $\rho = 0.7$, variance falls to $1 - \rho^2 = 0.51$ of its old
value, so **~1.5M per arm** (deep dive 6.4).

**Concurrent capacity.** One layer holds 200M users ÷ 6M per two-arm experiment ≈ **33**
experiments of that size at once; 20 layers ≈ 660. Most experiments target a surface or country,
or accept a larger MDE, so 2,000 concurrent is plausible, but only with layers and variance
reduction.

**Scorecard computation:** the per-(experiment, user) cumulative table is 200M × 15 = 3B rows; at
100 metrics × 8 B that is 2.4 TB. The output, sufficient statistics per (experiment, variant,
metric, segment), is 2,000 × 2.5 × 100 × 10 segments × 8 numbers = **40M numbers**: tiny.

**So what**

1. **Assignment must be a local function**, not a service: 700k/s peak and an availability
   requirement of "never fail" rule out a network call.
2. **Users are the scarce resource**: 3M per arm for a 1% effect on conversion. Layers (overlap
   experiments safely) and CUPED (half the users) are capacity features, not statistics trivia.
3. **The heavy part is one daily join** (exposures × per-user metrics, 3B rows), after which
   everything collapses to sufficient statistics small enough to analyze any way you like in seconds.
4. **Exposure logging is the integrity bottleneck**: 104k/s of events whose *loss rate must be
   equal across arms*, a much stricter property than "mostly delivered".

---

## 3. API design

**Create an experiment** (control plane, idempotent by `key`):

```http
POST /v1/experiments
{
  "key": "checkout_one_page_v2", "layer": "checkout", "unit": "user_id",
  "allocation_buckets": 2000,
  "variants": [{"name": "control", "weight": 50}, {"name": "one_page", "weight": 50}],
  "targeting": {"platform": ["ios", "android"], "country": ["IN", "BR"]},
  "primary_metric": "orders_per_user",
  "secondary_metrics": ["revenue_per_user", "checkout_conversion"],
  "guardrails": [{"metric": "crash_rate", "max_rel_increase": 0.05, "auto_stop": true},
                 {"metric": "p95_page_load_ms", "max_rel_increase": 0.03, "auto_stop": true}],
  "analysis": {"method": "fixed_horizon", "duration_days": 14, "alpha": 0.05, "cuped": true, "mde_rel": 0.01},
  "owner": "team-checkout"
}
```

```json
201 Created
{ "id": "exp_4812", "status": "draft", "salt": "c3f1a9", "config_version": null,
  "power": { "users_per_arm_needed": 1520000, "new_eligible_users_per_day": 410000,
             "estimated_days": 8, "note": "14-day plan covers two full weeks" } }
```

The platform computes power **at creation** from the metric's historical variance: an
underpowered experiment is rejected or flagged before it wastes two weeks of traffic.

**Lifecycle:** `POST /v1/experiments/{id}:start`, `:ramp {"allocation_buckets": 5000}`,
`:stop {"reason": "..."}`. Each change produces a new immutable config version.

**SDK** (server and client, local evaluation):

```cpp
const std::string variant = experiments.get_variant("checkout_one_page_v2", user.id, ctx);  // ~1 µs, no I/O
if (variant == "one_page") render_one_page();  // the SDK logs the exposure here, once per unit per day
```

**Exposure event** (batched by the SDK every few seconds, at-least-once, dedupe key = `exposure_id`):

```json
{ "exposure_id": "x_9fd2", "unit_id": "u_42", "experiment": "exp_4812", "variant": "one_page",
  "config_version": 813, "ts": 1795011100123, "platform": "android", "sdk": "android-4.7.1" }
```

**Scorecard:**

```http
GET /v1/experiments/exp_4812/scorecard?through=2026-11-17
```

```json
{ "srm": { "p_value": 0.20, "status": "ok", "counts": {"control": 1503221, "one_page": 1500987} },
  "metrics": [
    { "metric": "orders_per_user", "control_mean": 0.4120, "treatment_mean": 0.4171,
      "delta_rel": 0.0124, "ci95_rel": [0.0031, 0.0217], "p_value": 0.009,
      "cuped": true, "variance_reduction": 0.46, "role": "primary" } ],
  "data_quality": { "exposure_lag_hours": 2, "bot_filtered_rel": 0.003 } }
```

Thin clients (web pages without an SDK) call `POST /v1/assignments {unit_id, attrs}` once per
session and receive all their variants; this is the only remote assignment path, served from the
same config at the edge.

---

## 4. Data model and storage choice

```text
experiments      (SQL, versioned)   id, key, layer_id, salt, unit, status, variants[{name, weight}],
                                    allocation [bucket_start, bucket_end), targeting rule,
                                    metrics, guardrails, analysis plan, owner, version
layers           (SQL)              id, name, salt, buckets = 10,000, bucket -> experiment map
config_snapshots (blob + CDN)       version, signed JSON, per-platform slices
exposures        (Kafka -> lake)    exposure_id, unit_id, experiment, variant, config_version, ts
metric_catalog   (SQL)              metric_id, source events, aggregation (count, sum, ratio num/den,
                                    percentile), filters, direction, owner, guardrail thresholds
user_day_metrics (lakehouse)        date, unit_id, metric values (columnar, sparse)
unit_exposure    (lakehouse)        experiment, unit_id, variant, first_exposed_at
cumulative       (lakehouse)        experiment, unit_id, variant, metric sums since first exposure,
                                    pre-period covariates
suff_stats       (OLAP)             experiment, variant, metric, segment, through_date ->
                                    n, Σy, Σy², Σx, Σx², Σxy, Σnum, Σden, Σnum², Σden², Σnum·den
results          (SQL)              experiment, metric, through_date, estimates, CI, p, flags
```

| Access pattern | Rate | Key | Store |
|---|---|---|---|
| Evaluate assignment | 694k/s peak | in-memory config | SDK, no I/O |
| Fetch config | Servers every 30 s; clients per app start | `platform, version` | CDN + ETag |
| Log exposure | 104k/s peak | `unit_id` partition | Kafka → lakehouse |
| NRT guardrail counts | Every 5 min | `(experiment, variant)` | Stream job state |
| Daily join | 3B rows | `unit_id` | Lakehouse (Spark/warehouse) |
| Read scorecard | ~10k/day | `experiment, date` | Results DB, computed from `suff_stats` |

**Why these choices.** Experiment config is small, relational and must be audited: SQL with
immutable versions. The SDK reads a **signed snapshot** from a CDN, so the control plane can be
down without affecting assignment (static stability, [`reliability`](../reliability/) section 14).
Logs are partitioned by `unit_id` so a unit's exposures and events co-locate for the join
([`messaging`](../messaging/) section 5). The analysis store holds **sufficient statistics**, not
raw rows: a few running sums from which every average, variance and ratio in section 6.4 can be
computed exactly, so re-running analysis with a different method is instant.

---

## 5. High-level design

```mermaid
flowchart LR
    UI["Experiment UI and API"] --> ES["Experiment service<br/>config, layers, ramps"]
    ES --> DB[("Config DB<br/>versioned")]
    ES --> PUB["Config publisher<br/>validate, sign, slice"]
    PUB --> CDN["Config CDN and store"]
    CDN --> SSDK["Server SDKs<br/>local hashing"]
    CDN --> CSDK["Client SDKs<br/>mobile, web"]
    SSDK -->|"exposures"| COL["Event collector"]
    CSDK -->|"exposures, product events"| COL
    APP["Product services"] -->|"product events"| COL
    COL --> K["Kafka<br/>exposures, events"]
    K --> NRT["NRT stream job<br/>exact dedupe, guardrail counts"]
    NRT --> GM["Guardrail monitor<br/>sequential tests"]
    GM -->|"auto-stop, allocation 0"| ES
    K --> LH[("Lakehouse<br/>events, exposures")]
    CAT["Metric catalog"] --> MP["Daily metric pipeline<br/>per-user metrics, joins"]
    LH --> MP
    MP --> SS[("Sufficient statistics<br/>experiment, variant, metric")]
    SS --> STATS["Statistics service<br/>SRM, delta, CUPED, sequential"]
    STATS --> SC["Scorecards and alerts"]
```

- **Control plane** (UI, experiment service, publisher): validates configs (no overlapping
  buckets in a layer, metrics exist, power adequate), signs and publishes snapshots. It is off the
  data path.
- **SDKs:** hash, compare against bucket ranges, return a variant, log exposures. Same hash, same
  test vectors in every language.
- **Two analysis paths:** a streaming path for **safety** (a dozen guardrail metrics, 5-minute
  updates, auto-stop) and a batch path for **decisions** (hundreds of metrics, complete data, bot
  filtering, late events). This is a Lambda architecture by design
  ([`stream_processing`](../stream_processing/) section 15): the two paths answer different
  questions, so their small disagreements do not matter.

**Critical path: assignment and exposure**

```mermaid
sequenceDiagram
    participant C as Config CDN
    participant S as SDK in process
    participant A as App server
    participant K as Kafka
    participant N as NRT job
    participant L as Lakehouse
    S->>C: poll every 30 s with etag v812
    C-->>S: 304, or signed snapshot v813
    A->>S: get_variant checkout_one_page_v2 for unit u_42
    S->>S: layer bucket = hash of layer salt and u_42 mod 10,000 = 1,733
    S->>S: experiment owns buckets 0 to 1,999, second hash picks one_page
    S-->>A: one_page in about 1 microsecond
    A->>A: render one-page checkout, the trigger point
    A->>S: exposure
    S->>S: first exposure today for this pair, enqueue
    S->>K: batch every 5 s with config version
    K->>N: exact dedupe by experiment and unit, counts per variant
    K->>L: hourly partition for the daily pipeline
```

**Critical path: guardrails and the daily scorecard**

```mermaid
sequenceDiagram
    participant N as NRT job
    participant G as Guardrail monitor
    participant E as Experiment service
    participant P as Config publisher
    participant M as Metric pipeline
    participant T as Stats service
    participant O as Owner
    loop every 5 minutes
        N->>G: crash and error counts per variant
        G->>G: always-valid test against the guardrail threshold
    end
    alt harm detected
        G->>E: set treatment allocation to 0, reason crash_rate
        E->>P: publish config v814, live in under 60 s
        G->>O: page with the evidence
    end
    M->>M: 02:00 close yesterday, per-user metrics, join exposures
    M->>T: sufficient statistics per experiment, variant, metric
    T->>T: SRM first, then delta method, CUPED, confidence intervals
    T-->>O: scorecard, or an SRM banner that hides the results
```

---

## 6. Deep dives

### 6.1 Assignment: salted hashing, layers and namespaces

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Random per request | `random() < 0.5` | Trivial | Not sticky: a user flips between variants | Never for user experiences |
| Stored assignments | Assign once, store (user, experiment) → variant in a DB | Arbitrary allocation logic, easy audit | A lookup per evaluation (700k/s), a dependency that can fail, 3B rows | Rare: assignments that must survive config loss |
| Hash, fully overlapping | variant = H(experiment salt, unit) per experiment, independently | Every user in every experiment; maximum power | Conflicting experiments on the same parameter (two button colours) collide | Independent features |
| **Hash with layers** | A layer is a set of mutually exclusive experiments; a unit gets one bucket per layer; layers overlap | Exclusive where needed, overlapping across layers; no state | Layer design is a governance job | **Default** (Google's overlapping infrastructure, KDD 2010) |

**The mechanism.** Two hashes: the layer salt picks the bucket (which experiment, if any), the
experiment salt picks the variant:

```cpp
constexpr std::uint64_t BUCKETS = 10'000;

// The first 8 bytes of SHA-256("salt:unit_id"), read as one number, modulo the number of buckets.
// 10^4 does not divide 2^64 exactly, but the resulting bias is negligible.
std::uint64_t bucket(const std::string& unit_id, const std::string& salt) {
    return from_be(sha256(salt + ":" + unit_id).substr(0, 8)) % BUCKETS;
}

std::optional<std::string> assign(const std::string& unit_id, const Layer& layer) {
    const Experiment* exp = layer.experiment_for(bucket(unit_id, layer.salt));  // disjoint ranges
    if (!exp || !exp->targeting.matches(unit_id)) return std::nullopt;
    return exp->variant_for(bucket(unit_id, exp->salt));  // second, independent split: [0, 5000) = treatment
}
```

Properties that matter in an interview:

- **Sticky and stateless:** same inputs, same answer, in any process, region or language. Specify
  the hash and ship test vectors to every SDK: language built-ins (Java `hashCode`, C++ `std::hash`,
  Python's randomized `hash()`) disagree across platforms or processes.
- **Independence across layers:** different salts make a unit's bucket in layer A uncorrelated
  with its bucket in layer B, so experiment A's treatment group contains a 50/50 mix of B's arms.
- **Monotone ramps:** growing an experiment from buckets [0, 2,000) to [0, 5,000) keeps existing
  units in place; growing treatment from [0, 1,000) to [0, 5,000) of the inner split only moves
  units from control to treatment, never back. Re-randomizing during a ramp makes users flip and
  invalidates the analysis.
- **New salt per iteration:** re-running "v2 of the same test" with the old salt puts the same
  users in treatment, carrying over what they learned. Fresh salt, fresh randomization.
- **Unit choice:** user ID when logged in; device or cookie when logged out (accept dilution when
  one person has several cookies); city × hour for marketplaces (6.5). The analysis unit must
  equal the randomization unit, or you need the delta method (6.4).

### 6.2 Exposure logging, triggering and sample ratio mismatch

**Why trigger.** If only $q$ = 10% of assigned users ever reach checkout, analyzing all assigned
users makes the effect per user ten times smaller: 5.0% → 5.1% among checkout users (+0.1 percentage
points, which is +2% relative) is 0.50% → 0.51% of everybody. The sample size grows as
$\sigma^2/\delta^2$, so intent-to-treat needs up to
**100x the analysed users** (when the untriggered users add about as much variance as the
triggered ones). Triggered analysis needs the original $n$ triggered users, but to collect them
you still assign $n/q$ users, so the real saving is $1/q$ = **10x the traffic or duration**, not
100x. It is "up to" $1/q$: untriggered users who never convert add little variance. In this example
the variance per user falls from 0.0475 to 0.005, so intent-to-treat needs 10.5x the analysed users,
about the same $n/q$, and triggering saves almost nothing. Log an
exposure where the experience diverges and analyze exposed users only.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Intent-to-treat (all assigned) | Analyze everyone in the bucket | Unbiased by construction | Diluted: up to $1/q$ more traffic (10x at $q$ = 10%) | Small surfaces where everyone triggers |
| Exposure in treatment only | Log only when treatment code runs | Simple | No comparable control population: biased | Never |
| **Triggered with counterfactual logging** | Both arms log at the same decision point ("would have seen the one-page checkout") | Unbiased and undiluted | Every arm must evaluate the trigger identically | **Default** |

**Sample ratio mismatch (SRM)** is the most important data-quality check: if the design is 50/50
but exposures arrive 50.25/49.75, something removed users non-randomly, and every metric is
suspect. Test it with a chi-square goodness-of-fit on unit counts. Example: 1,000,000 vs 990,000
with 995,000 expected in each:

```math
\chi^2 = \frac{(1{,}000{,}000 - 995{,}000)^2}{995{,}000} + \frac{(990{,}000 - 995{,}000)^2}{995{,}000} = 2 \times 25.1 = 50.3,\quad p \approx 10^{-12}
```

Each term is (observed − expected)² ÷ expected. With two groups the sum is the square of a normal
deviation, so this split is √50.3 = 7.1 standard deviations from an even one.
A 0.5% imbalance that no human would notice is decisive at this scale. Use a strict threshold
(p < 0.001) because the check runs on every experiment every day, and **hide the scorecard**
behind an SRM banner when it fails: the most valuable thing the platform does is stop people from
trusting broken results. Typical causes: the treatment crashes and loses the batch of exposures
it had queued; a redirect drops users; bot filtering removes more of one arm; the trigger is
evaluated differently in each arm; a mobile client logs exposures on the next session and treatment
users return less.

**Exact counts, not sketches.** A HyperLogLog with 2¹⁴ registers has 0.81% standard error
([`probabilistic`](../probabilistic/) section 8). With 4M units (2M per arm) the binomial noise
of one arm's count is $\sqrt{4\text{M} \times 0.25} / 2\text{M} = 0.0005$, or 0.05%, **16x** finer than the
sketch's 0.81%. Propagated into the treatment share $s$: a 1% error in one count moves $s$ by
$s(1-s)$ × 1% = 0.25%, and two independent errors combine to √2 times one, so the sketch gives
0.25 × √2 × 0.81% ≈ 0.29% against the share's own standard
deviation $\sqrt{0.25/4\text{M}} = 0.00025$, or 0.025%: **~11x** too coarse. Either way (11–16x) the
sketch's error swamps the imbalances SRM exists to detect. The NRT job therefore keeps exact keyed state per
(experiment, unit): 3B pairs × 16 B ≈ 48 GB across the job's state backend.

### 6.3 The metric pipeline: batch for decisions, streaming for safety

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Query-time SQL | Each scorecard runs SQL over raw events | No pipeline | Inconsistent definitions, slow, expensive repeated scans | Prototypes |
| **Daily batch + catalog** | One job per day computes per-user metrics from catalog definitions, joins exposures, writes sufficient statistics | Complete data, late events, bot filtering, one definition per metric | 24 h latency | **Decision scorecards** |
| Streaming for everything | All metrics computed incrementally in a stream job | Fresh | Late data, bot filtering, recomputation on definition changes are all hard; costly | Rarely worth it |
| **Streaming for guardrails** | A dozen health metrics per (experiment, variant) every 5 min | Fast harm detection | Approximate, smaller metric set | **Safety** |

**Order of operations in the batch job** (each step is a classic bug when skipped):

1. Filter bots and internal traffic; close yesterday's partition after the watermark, the time up to which
   every event has probably arrived (late mobile
   events arrive for hours: [`stream_processing`](../stream_processing/) section 9).
2. Compute **per-user** daily values for each metric from catalog definitions.
3. Keep only events **after the unit's first exposure**: pre-exposure activity is noise that
   dilutes the effect (and with triggered analysis, can bias it).
4. Update the per-(experiment, unit) **cumulative** table. You cannot add daily sufficient
   statistics: with $y_{ud}$ the value of user $u$ on day $d$, the variance of a user's total over 14
   days needs $\sum_u (\sum_d y_{ud})^2$, which is not $\sum_d \sum_u y_{ud}^2$. One user with 1 and
   2 orders on two days: (1 + 2)² = 9, but 1² + 2² = 5.
5. Aggregate to sufficient statistics per (experiment, variant, metric, segment).

The join is 3B (experiment, unit) rows against 200M users' daily metrics, partitioned by
`unit_id` so it is a co-partitioned join with no skew except for bots and test accounts (filter
them in step 1, or they become the skewed key of [`stream_processing`](../stream_processing/)
section 5).

### 6.4 The statistics service: variance, ratio metrics, CUPED and peeking

Every average and ratio below is computed from the sufficient statistics, so the service runs on small
data and the methods can evolve without re-running the pipeline (percentiles need histograms, and
capped metrics a second pass over the per-user values). The experimentation-statistics
section of [`observability`](../observability/) implements SRM, CUPED and a peeking simulation,
and the ML repo's [evals module](https://github.com/aman1117/ml/tree/main/evals) section 7 the
paired and two-sample tests.

**The basic test.** For a per-user metric, difference of means with Welch's standard error
$\sqrt{s_T^2/n_T + s_C^2/n_C}$; report relative effects with a delta-method interval (the ratio of
two means is itself a ratio).

**Ratio metrics and the delta method.** Click-through rate = total clicks ÷ total page views, with
users randomized. Treating page views as independent is wrong: one user's page views are
correlated. In a group of $m$ values that share a correlation $\rho$, each value adds its own
variance plus a share $\rho$ with each of the $m - 1$ others, so the true variance is $1 + (m-1)\rho$
times the naive one (the **design effect**). With 20 page views per user and an intra-user
correlation of 0.1 that is $1 + 19 \times 0.1 = 2.9$: the standard error is too small by a factor
$\sqrt{2.9} = 1.7$, and a nominal 5% test rejects whenever a normal value passes 1.96 / 1.7 = 1.15,
about 25% of the time. The fix treats the metric as a ratio of two per-user averages
$\bar{X}/\bar{Y}$ (clicks per user ÷ page views per user):

```math
\mathrm{Var}\!\left(\frac{\bar{X}}{\bar{Y}}\right) \approx \frac{1}{n\,\mu_Y^2}\left(\sigma_X^2 - 2R\,\sigma_{XY} + R^2\sigma_Y^2\right),\qquad R = \frac{\mu_X}{\mu_Y}
```

Why: for small errors a curve is its tangent line. A bit more $X$ raises the ratio by $dX/\mu_Y$, a bit
more $Y$ lowers it by $R \cdot dY/\mu_Y$, so the ratio is as noisy as $(X - RY)/\mu_Y$ averaged over
$n$ users ($\sigma_{XY}$ is the covariance of the two).
All of it comes from $n, \sum x, \sum y, \sum x^2, \sum y^2, \sum xy$ per variant (Deng, Knoblich and
Lu, KDD 2018). The same machinery covers any metric whose analysis unit (page view, session) is
finer than the randomization unit (user).

**CUPED.** Much of the variance in "orders per user" is who the user is, which the pre-experiment
period already reveals. With covariate $X$ = the same metric over the two weeks before exposure:

```math
Y^{\text{cv}} = Y - \theta\,(X - \bar{X}),\qquad \theta = \frac{\mathrm{Cov}(X, Y)}{\mathrm{Var}(X)},\qquad \mathrm{Var}(Y^{\text{cv}}) = (1 - \rho^2)\,\mathrm{Var}(Y)
```

$\theta$ is the slope of the line that best predicts $Y$ from $X$, so CUPED subtracts what the past
already predicted and keeps the rest, a share $1 - \rho^2$ of the variance. Four users who ordered
1, 3, 5, 7 times before and 2, 3, 6, 7 times now ($\theta = 0.9$) become 4.7, 3.9, 5.1, 4.3: the same
average, 4.5, with far less spread. At $\rho = 0.7$ variance halves, which halves the users needed
(3.0M → 1.5M per arm) or shrinks
the detectable effect by a factor $1/\sqrt{0.51} \approx 1.4$. Estimate $\theta$ pooled across arms (so it
cannot absorb the treatment effect); units without a pre-period get $X = 0$ plus a 0/1 flag that says so.
CUPED does nothing for metrics with no pre-period signal (first-time visitors' conversion), which
is why the scorecard reports the achieved variance reduction per metric (Deng, Xu, Kohavi and
Walker, WSDM 2013).

**Peeking.** Checking a fixed-horizon p-value daily and stopping at the first p < 0.05 inflates
false positives: with 5 looks to ~14%, with 10 to ~19%, with 100 to ~37% (Armitage, McPherson and
Rowe, 1969). These rates count both directions. In a 14-day test checked every morning, about one
null change in five looks significant at some point (22%): half of them as a loss, half as a win, so
about one useless change in ten ships.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Fixed horizon | Pre-registered duration; results hidden or marked provisional until then | Most power at the horizon, simplest | Users peek anyway; no early stop | **Decision metrics** |
| Group sequential (alpha spending) | Planned looks with boundaries (O'Brien-Fleming: strict early, near nominal at the end) | Early stopping for big effects, little power loss | Looks must be planned | Expensive experiments |
| Always-valid inference (mSPRT) | p-values and intervals valid at any stopping time (Johari et al., KDD 2017) | Monitor continuously | Wider intervals at any fixed time | **Guardrails, auto-stop** |
| Bayesian posterior | Report P(treatment better) | Intuitive | Optional stopping still changes frequentist error rates; priors are a debate | Teams that accept the trade |

**Choice:** fixed horizon in whole weeks (weekday/weekend seasonality) for decisions, with the
dashboard showing "day 6 of 14, not yet decidable"; always-valid tests for guardrails, checked
every 5 minutes. **Many metrics:** 100 metrics at $\alpha = 0.05$ give ~5 false "significant"
movements per experiment by chance; decisions use the pre-declared primary metric, secondary
metrics are corrected (Benjamini-Hochberg false discovery rate) and labelled as exploratory.
Heavy-tailed metrics (revenue) are capped at a high percentile before analysis; percentile metrics
(p95 latency per user) use the delta method on quantiles or a bootstrap clustered by user.

### 6.5 Guardrails, auto-stop and interference

**Guardrail tiers:**

| Tier | Metrics | Path | Action |
|---|---|---|---|
| Health | Crash rate, error rate, p95 latency, page load | NRT, every 5 min, always-valid test | **Auto-stop** (allocation → 0) and page |
| Business | Revenue, orders, retention | Daily batch | Alert owner; block ramp |
| Trust | SRM, exposure lag, bot share, A/A drift | Daily and NRT | Hide results; alert platform team |

**Is 15 minutes realistic at 1% traffic?** Assume ~20M users active in a peak hour, so 200k in a
1% treatment; baseline crash rate 0.1% per user-hour gives 200 crashes per hour, 50 per 15
minutes. If treatment doubles it, 100 vs 50 expected. A random count around 50 varies by about
√50 ≈ 7 (the Poisson rule), so this is $z \approx (100 - 50)/\sqrt{50} \approx 7$ standard deviations.
Severe regressions are caught within one 15-minute window even at 1%; subtle ones (+5%) need the
daily path and full ramp. Auto-stop only ever **reduces** exposure (set allocation to 0 through
the normal config push, live in < 60 s); it never ships a winner on its own.

**Ramping** follows the same logic: 1% (catch crashes) → 5% → 25% → 50% (power for decision
metrics), with guardrails as gates at every stage: progressive delivery from
[`reliability`](../reliability/) section 13 with statistics attached.

**Interference.** The analysis assumes one unit's outcome does not depend on another's assignment
(SUTVA). Marketplaces and social products break it: a pricing treatment that makes treatment riders
book faster takes drivers from control riders, so the measured difference overstates the effect
(control is made worse, treatment cannot be made better at 100%).

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| User randomization | Standard A/B | Most units, most power | Biased under interference | No shared resource |
| Cluster randomization | Randomize groups (graph clusters, ego networks, schools) | Contains spillover within clusters | Fewer units, clusters differ | Social features (LinkedIn's network-effect tests) |
| Geo randomization | Randomize markets | Contains marketplace spillover | Few units, markets differ a lot | Large, long-term changes |
| **Switchback** | Unit = (region, time window); each window randomly gets A or B | Many units from few regions; contains spillover | Carryover between windows; only for effects that act within a window | **Marketplace algorithms** (pricing, dispatch) |
| Budget split | Split ads budgets so each arm has its own marketplace | Removes budget cannibalization | Halves each marketplace | Ads auctions |

**Switchback numbers.** 30 cities × 24 one-hour windows × 14 days = **10,080 units**, ~5,040 per
arm. If a window's metric (say, completed trips per open request) has a coefficient of variation
(standard deviation ÷ mean) of
20% after city and hour-of-week fixed effects, the standard error of each arm's mean is
$0.2/\sqrt{5{,}040} \approx 0.0028$, or 0.28%, and of the difference √2 times that, ~0.4%, so the MDE
is ~2.8 × 0.4% ≈ **1.1%** (2.8 = 1.96 + 0.84, as in section 2):
coarser than a user-level test but unbiased. Discard the first 10–15 minutes of each window as a
burn-in for carryover, analyze at the window level with cluster-robust standard errors, and design
windows longer than the effect's memory (a driver's repositioning, a surge decay). The ride-hailing
design in [`12-ride-hailing.md`](12-ride-hailing.md) uses exactly this.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x experiments (20k) | Config 20 MB per SDK; layers full; false discoveries | Per-service and per-surface config slices; more layers per surface; FDR control; most flags as guarded rollouts, not powered tests (variant 3) |
| 10x users | Daily join 30B rows | Incremental cumulative tables; pre-aggregate by (variant combination, segment) before the join |
| Metrics × segments explode | Scorecard compute and false positives | Compute segments on demand from sufficient statistics; pre-declare segments of interest |
| Faster decisions | 24 h latency | Hourly partitions with always-valid inference on decision metrics; keep daily as the record |

**Multi-region.** Assignment needs no coordination: same config version, same hash, same answer in
every region. Config snapshots replicate through the CDN; exposures and events flow to regional
Kafka clusters and are mirrored to the analysis region. The only cross-region concern is config
version skew during a push: exposures carry `config_version`, and the analysis excludes or
separates units exposed under a superseded allocation.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Bad config push (overlapping buckets, 100% treatment) | Publisher validation, canary of config to 1% of servers | Reject invalid configs; staged config rollout; one-click revert | None if caught |
| Config CDN unreachable | SDK fetch errors | Last-known-good snapshot; if none, defaults (control) | Experiments pause, product works |
| Exposure loss in one arm | SRM check | Hide results; find the cause (crash, redirect, logging path) | Wrong decision avoided |
| Daily pipeline late | Freshness SLO | Scorecard marked stale; never shows partial days as final | Decisions wait a day |
| Statistics bug | Continuous A/A tests: p-values should be uniform, ~5% "significant" at 0.05 | Block releases of the stats service that fail A/A calibration | Wrong decisions avoided |
| Treatment causes outage | NRT guardrails | Auto-stop within one window | Bounded by allocation × minutes |
| Identity changes (logged-out → logged-in) | Units with exposures in both arms | Analyze by the randomization unit; measure the cross-arm contamination rate | Diluted effects |

**A/A tests are the platform's negative control**, the same idea as every check in this repo: run
hundreds of experiments with identical arms through the full pipeline; the share with p < 0.05 must
be ~5% and the p-values uniform. A platform that has never shown its A/A distribution has not
shown that it works.

---

## 9. Security, privacy and abuse

- **Ethics review.** Experiments on people need policy: no experiments that deliberately degrade
  safety, wellbeing or fairness without review (the 2014 Facebook emotional-contagion study, Kramer
  et al., PNAS 2014, triggered a public debate on exactly this).
- **Confidential results.** Scorecards reveal unreleased features and revenue movements: role-based
  access, audit logs, and restricted experiments whose results only owners see.
- **Config leakage.** Client configs reveal experiment and feature names: use opaque keys on
  clients, evaluate sensitive experiments server-side.
- **Tampering.** Clients can forge variants or exposures: trust server-side assignment for anything
  that matters (prices), sign client configs, drop exposures inconsistent with the hash.
- **Privacy.** Exposures and metrics are personal data: pseudonymous unit IDs, retention limits,
  deletion propagated to cumulative tables; results are aggregates with minimum cell sizes for
  small segments.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| SDK assignment errors | < 0.001% of evaluations (failures return control) |
| Config propagation | p99 < 60 s to servers |
| Exposure delivery | > 99.9% within 1 h; loss rate equal across arms (SRM pass rate) |
| Scorecard freshness | 99% of experiments updated by 09:00 |
| Guardrail detection | Synthetic "bad treatment" detected and stopped within 15 min |
| A/A calibration | Share of A/A tests with p < 0.05 within [3%, 7%] over ~450 tests (5% ± 1.96 × √(0.05 × 0.95 / 450)) |
| SRM rate | Tracked per SDK/platform; a rise points at a logging bug |

Dashboards: exposure volume by SDK version (a new client release that stops logging shows as SRM in
every experiment it touches), NRT vs batch agreement on guardrail metrics, pipeline stage
latencies, experiments by state (underpowered, running past horizon, stopped by guardrails).
Platform alerts use burn rates on these SLOs ([`observability`](../observability/) section 12).

---

## 11. Cost

Assumed prices, labelled: Kafka broker \$1,000/month; general compute box \$500/month; object
storage \$0.02/GB-month; batch compute \$0.04/core-hour; CDN egress \$0.01/GB.

| Item | Arithmetic | \$/month |
|---|---|---|
| Kafka for exposures and events (shared with analytics) | ~20 brokers × \$1,000 | 20,000 |
| NRT stream jobs (dedupe state, guardrails) | 40 boxes × \$500 | 20,000 |
| Lakehouse storage, 400 days | (2.4 + 0.36) TB/day × 400 = 1.1 PB × 10⁶ GB/PB × \$0.02 | 22,000 |
| Daily batch (metrics, joins, segments, backfills) | ~2,000 core-hours/day × 30 × \$0.04 | 2,400 |
| Ad-hoc deep-dive queries | assumed | 20,000 |
| Config CDN | 200M × 2 × 75 KB × 30 = 900 TB × \$0.01/GB, mostly saved by ETags | ≤ 9,000 |
| Control plane, stats service, UI | 20 boxes × \$500 | 10,000 |
| **Total** | | **≈ \$103k** |

**The real costs are elsewhere.**

- **A bad change that runs undetected.** A business with \$10B annual revenue that runs a treatment
  costing 1% of revenue on 50% of traffic for 14 days loses
  \$10B × 14/365 × 0.5 × 1% ≈ **\$1.9M**, about 19 months of this platform's infrastructure.
  Guardrails and correct statistics pay for the platform many times over.
- **Traffic.** Users per experiment are finite: CUPED (half the users) and triggering (up to
  10x less traffic when 10% of users trigger, section 6.2) double or multiply experiment capacity at
  no infrastructure cost.
- **Wrong decisions.** A peeked, unpowered or SRM-broken "win" ships a null or negative change and
  teaches the organization to distrust experiments. That cost compounds.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Feature flags with a percentage rollout and a dashboard | Layers, exposure logging, metric catalog, guardrails | The product is a trustworthy decision; sizes the platform in users per experiment and builds trust checks (SRM, A/A) into the workflow |
| Data & storage | Store assignments in a DB | Stateless hashing; exposures and events joined daily | Sufficient statistics as the analysis contract; cumulative per-unit tables; exact counts for SRM |
| Scaling | Cache the assignment service | Local evaluation, config CDN, partitioned daily join | Capacity as statistical power: layers, CUPED, triggering; config slicing at 10x experiments |
| Failure handling | Retries on logging | SRM checks, auto-stop on guardrails | Platform-level negative controls (A/A), SRM by SDK version, scorecards hidden when invalid |
| Cost / operability | Infra cost | Pipeline cost and freshness | Cost of undetected harm and of wrong decisions dominates infra; prices them |
| Evolution | More dashboards | Sequential testing, ratio metrics | Interference designs (switchbacks, clusters), long-term holdouts, governance of metrics and layers |

**Principal-only insights**

1. **Trust is the product, and it is built with negative controls.** The platform runs continuous
   A/A tests, SRM checks per experiment and per SDK version, and hides results that fail them;
   a platform that shows numbers it cannot vouch for trains the company to ignore it.
2. **Capacity is statistical, not computational.** The binding resource is users per experiment;
   triggering, CUPED and layers are the scaling plan. Infrastructure is ~\$100k/month; traffic and
   decisions are worth far more.
3. **Separate the safety path from the decision path.** Streaming guardrails can be approximate
   and fast because they only ever reduce exposure; decision scorecards must be complete and
   pre-registered. Mixing them produces fast wrong decisions.
4. **Know when user randomization lies.** In marketplaces and social graphs the A/B difference is
   biased; the senior answer runs the A/B anyway, the principal answer picks the unit
   (switchback, cluster) and accepts the power loss.
5. **Do not build** a Bayesian/ML-heavy stats engine first: a correct t-test with delta method,
   CUPED, SRM and fixed horizons covers most decisions; invest in the metric catalog and data
   quality, where most wrong answers actually come from.

---

## 13. Common mistakes and red flags

- An assignment service called over the network on every request, or `random()` assignment.
- Logging exposure only in treatment, or analyzing all assigned users when 5% trigger.
- No SRM check; trusting results with a 50.3/49.7 split at millions of users.
- Page-view-level t-tests for per-user randomized ratio metrics (CTR) without the delta method.
- Adding daily variances to get the experiment's variance.
- Daily peeking with fixed-horizon p-values; 100 metrics with no correction.
- Re-randomizing on ramp, or reusing salts across iterations.
- User-level A/B for a pricing or dispatch algorithm in a two-sided marketplace.

---

## 14. Follow-up questions

1. Why not store each user's assignment in a database?
   <details><summary>Answer</summary>

   At ~700k evaluations/s it adds a network call and a failure mode to every product request, and
   it is unnecessary: a salted hash is deterministic, sticky and computable anywhere. Store
   assignments only when they cannot be recomputed (allocation logic depends on mutable state), and
   even then cache them locally. The exposure log is your record of who saw what.

   </details>

2. How do you ramp from 10% to 50% without invalidating the experiment?
   <details><summary>Answer</summary>

   Only add buckets: units already in the experiment keep their buckets and variants; new units
   join. Analyze with exposure dates (the population changed) or restart the analysis window at
   the ramp. Never change the salt or reshuffle ranges mid-experiment; if variant weights change,
   do it monotonically (only control → treatment moves), and prefer to keep weights fixed and
   change the experiment's share of the layer.

   </details>

3. An experiment shows SRM. What do you do?
   <details><summary>Answer</summary>

   Do not interpret any metric. Slice the SRM by platform, SDK version, browser, country, day and
   new vs returning users to locate it; check whether the treatment crashes (lost exposure
   batches), redirects, changes bot classification or delays logging. Fix the cause and restart
   with a new salt; past data from the broken period is usually unusable.

   </details>

4. Your metric is CTR and users are randomized. Why is a page-view t-test wrong?
   <details><summary>Answer</summary>

   Page views from the same user are correlated, so treating them as independent understates the
   variance by the design effect, ~2.9x with 20 views per user and correlation 0.1, giving ~25%
   false positives at nominal 5%. Use the delta method on per-user sums of clicks and views (or a
   bootstrap resampling users).

   </details>

5. When does CUPED not help, and can it introduce bias?
   <details><summary>Answer</summary>

   It helps in proportion to $\rho^2$, so not at all for metrics uncorrelated with pre-period
   behaviour (new users, first purchase). It is unbiased as long as the covariate is measured
   before exposure and $\theta$ is estimated pooled across arms; a covariate affected by the
   treatment (anything after exposure) biases the estimate.

   </details>

6. The PM wants to check daily and stop when significant. What do you offer?
   <details><summary>Answer</summary>

   Explain the inflation (with 14 daily looks about 1 in 5 null changes looks significant at some
   point, and about 1 in 10 looks like a win and ships), then offer what
   they actually need: always-valid intervals (mSPRT) that allow continuous monitoring, or a group
   sequential plan with 2–3 planned looks and alpha spending, plus automatic guardrail stops for
   harm. Keep the minimum of one full week for seasonality.

   </details>

7. An experiment has 100 metrics and 4 are significant. Ship?
   <details><summary>Answer</summary>

   By chance alone ~5 of 100 would be. Decide on the pre-declared primary metric; treat
   secondary movements with FDR control as hypotheses for a follow-up experiment; check that
   significant guardrails move in the expected direction. Look at the A/A false positive rate for
   these metrics if the platform tracks it.

   </details>

8. How do you know the platform itself is correct?
   <details><summary>Answer</summary>

   Continuous A/A tests through the full pipeline (p-values uniform, ~5% below 0.05), synthetic
   A/B tests with injected effects of known size (recovered within the CI ~95% of the time),
   SRM pass rate per SDK, and reconciliation of exposure counts with independent server logs.

   </details>

9. Novelty effects: the treatment wins in week 1 and fades. How do you measure the long term?
   <details><summary>Answer</summary>

   Plot the daily effect by days since first exposure (not by calendar day); run longer, or keep a
   long-term holdout (a small share of users kept on the old experience for months); for ads and
   ranking, measure user learning directly as Google did (Hohnhold, O'Brien and Tang, KDD 2015).
   Survivorship changes the population over time, so analyze fixed cohorts.

   </details>

10. How would you test a new messaging feature in a social network?
    <details><summary>Answer</summary>

    A message from a treated user reaches control users, so effects spill over. Randomize clusters
    of the social graph (users who mostly talk among themselves) and analyze at the cluster level;
    or compare user-level and cluster-level randomization side by side to measure the network
    effect itself (LinkedIn, KDD 2017). Expect less power: the number of clusters, not users, is
    your sample size.

    </details>

### Variants to practice

1. **A two-sided marketplace (ride hailing or delivery) wants to test a new surge-pricing algorithm.**

   <details><summary>What changes</summary>

   The randomization unit flips from user to (city, time window), because treated riders compete
   with control riders for the same drivers. With 30 cities × 24 hourly windows × 14 days you get
   10,080 units, and at a 20% coefficient of variation per window the MDE is ~1.1%, several times
   coarser than a user-level test on millions of riders could resolve: the sample size is now
   windows, so the experiment runs longer or tests larger effects. Carryover becomes the new
   bottleneck: drivers reposition across window boundaries, so you discard a burn-in at the start
   of each window and pick windows longer than the
   effect's memory. Assignment is still a salted hash, of `city:window_start` instead of `user_id`,
   and the NRT path needs per-window aggregates keyed by event time, the windows and watermarks of
   [`stream_processing`](../stream_processing/) sections 8–9 (see
   [`12-ride-hailing.md`](12-ride-hailing.md)).

   </details>

2. **Product wants traffic to shift automatically to the winning variant within hours (headlines, thumbnails, notification copy).**

   <details><summary>What changes</summary>

   The goal flips from inference ("is B better, with a valid p-value?") to reward (lose as little
   as possible while learning), so fixed allocation becomes a multi-armed bandit: Thompson sampling
   updates allocation every few minutes from per-arm successes and trials. A headline that lives 6
   hours cannot wait for a 14-day test; the NRT path becomes the decision path, so exact per-arm
   counts with exactly-once state ([`stream_processing`](../stream_processing/) section 12) matter
   more than the batch pipeline. Two checks change: SRM no longer applies (allocation moves on
   purpose), so log the propensity of every assignment and check those instead; and naive means
   from adaptively collected data are biased, so any later analysis uses inverse-propensity
   weighting. Assignment keeps hashing for stickiness within a session, with allocation ranges that
   move between config versions: each version sets arm $k$'s share to the posterior probability
   that it is best (draw from each arm's Beta(successes + 1, failures + 1) many times and count
   wins; Russo et al., *A Tutorial on Thompson Sampling*, 2018), and the logged share is the
   propensity. The Beta distribution says how plausible each success rate is: after 3 successes in 4
   trials it is 0.67 ± 0.18, after 30 in 40 it is 0.74 ± 0.07, so an arm with little data still wins some
   draws. The same bandit-plus-propensity pattern drives new-item exploration in
   [`29-recommendation-system.md`](29-recommendation-system.md) section 6.4.

   </details>

3. **The company wants every feature flag to be an experiment: 50,000 concurrent experiments.**

   <details><summary>What changes</summary>

   Config breaks first: 50,000 × 1 KB = 50 MB per SDK, so the decision flips from one global
   snapshot to per-service and per-surface slices fetched lazily (a client sees only the flags its
   screens use), distributed and cached like any hot read ([`caching`](../caching/)). Statistics
   break second: 50,000 experiments × 20 metrics at $\alpha = 0.05$ produce ~50,000 false
   "significant" movements per cycle, so most flags become **guarded rollouts** (guardrails and
   SRM only, no decision metrics) and only declared experiments get powered scorecards with FDR
   control. The daily join grows from 15 to hundreds of experiments per user, so pre-aggregate by
   variant combination and compute per-experiment statistics incrementally. Layer governance
   (which flags may overlap) becomes an automated conflict check at flag creation, fed by the
   config change log of [`messaging`](../messaging/).

   </details>

4. **Leadership asks for the effect of ad load over 6–12 months, not 2 weeks.**

   <details><summary>What changes</summary>

   Duration flips the design: users learn (ad blindness, changed visit frequency), so a 2-week
   test measures the short-term effect and can even get the sign wrong (Google's KDD 2015 study of
   user learning on ad load). You add a **long-term holdout**: ~1% of users kept on the old ad load
   for a year, which costs the revenue difference on 1% of traffic (at a 5% revenue gap, 0.05% of
   revenue) and must be priced and approved. Unit stability becomes the bottleneck: cookies churn,
   so a holdout of logged-out cookies decays within weeks; use logged-in IDs and analyze fixed
   cohorts, because retention differences change who remains in each arm. Pair the holdout with
   surrogate metrics validated against it so most experiments can still decide in 2 weeks. The
   statistics (cohort analysis, CUPED with long pre-periods) are in
   [`observability`](../observability/).

   </details>

---

## 15. Real-world references

- **Google.** Tang, Agarwal, O'Brien and Meyer, *Overlapping Experiment Infrastructure: More,
  Better, Faster Experimentation*, KDD 2010 (layers, domains, launch layers, hashing); Hohnhold,
  O'Brien and Tang, *Focusing on the Long-term: It's Good for Users and Business*, KDD 2015 (user
  learning, long-term holdouts for ad load).
- **Microsoft (Bing, ExP).** Kohavi, Deng, Frasca, Walker, Xu and Pohlmann, *Online Controlled
  Experiments at Large Scale*, KDD 2013; Deng, Xu, Kohavi and Walker, *Improving the Sensitivity of
  Online Controlled Experiments by Utilizing Pre-Experiment Data*, WSDM 2013 (CUPED); Deng, Knoblich
  and Lu, *Applying the Delta Method in Metric Analytics: A Practical Guide with Novel Ideas*, KDD
  2018; Fabijan et al., *Diagnosing Sample Ratio Mismatch in Online Controlled Experiments: A
  Taxonomy and Rules of Thumb for Practitioners*, KDD 2019.
- **The book.** Kohavi, Tang and Xu, *Trustworthy Online Controlled Experiments: A Practical Guide
  to A/B Testing*, Cambridge University Press, 2020.
- **Sequential testing.** Armitage, McPherson and Rowe, *Repeated Significance Tests on
  Accumulating Data*, Journal of the Royal Statistical Society A, 1969; Johari, Koomen, Pekelis and
  Walsh, *Peeking at A/B Tests: Why it matters, and what to do about it*, KDD 2017 (always-valid
  p-values, Optimizely).
- **LinkedIn.** Xu et al., *From Infrastructure to Culture: A/B Testing Challenges in Large Scale
  Social Networks*, KDD 2015 (the XLNT platform); Saveski et al., *Detecting Network Effects:
  Randomizing Over Randomized Experiments*, KDD 2017.
- **Netflix, Booking.com, Spotify, Uber.** Netflix Technology Blog, *It's All A/Bout Testing: The
  Netflix Experimentation Platform*, 2016; Kaufman, Pitchforth and Vermeer, *Democratizing Online
  Controlled Experiments at Booking.com*, 2017; Spotify Engineering, *Spotify's New
  Experimentation Platform*, 2020; Uber Engineering, *Under the Hood of Uber's Experimentation
  Platform*, 2018.
- **Marketplaces.** DoorDash Engineering, *Switchback Tests and Randomized Experimentation Under
  Network Effects at DoorDash*, 2018; Bojinov, Simchi-Levi and Zhao, *Design and Analysis of
  Switchback Experiments*, Management Science, 2023.
- **Ethics.** Kramer, Guillory and Hancock, *Experimental evidence of massive-scale emotional
  contagion through social networks*, PNAS 2014, and the debate it started about consent in
  online experiments.
- **Companion code:** the experimentation-statistics section of [`observability`](../observability/)
  (SRM, peeking, CUPED); [`probabilistic`](../probabilistic/) (why sketches cannot do SRM);
  [`stream_processing`](../stream_processing/) (windows and exactly-once state for the NRT path);
  the ML repo's [evals module](https://github.com/aman1117/ml/tree/main/evals) (bootstrap,
  clustered standard errors, paired tests, sample size).

Related designs: [`29-recommendation-system.md`](29-recommendation-system.md) (every ranking change
is evaluated here), [`12-ride-hailing.md`](12-ride-hailing.md) (switchbacks),
[`16-metrics-monitoring.md`](16-metrics-monitoring.md) (the NRT counting path at scale),
[`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) (exactly-once event counting).
