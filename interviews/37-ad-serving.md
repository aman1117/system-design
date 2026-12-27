# Design an ad serving system (Google/Meta Ads-style)

> **Asked at:** Google (Search and display ads), Meta (Feed and Reels ads), Amazon Ads, Microsoft Advertising, TikTok/ByteDance, Pinterest, Snap, LinkedIn, X, retail-media teams (Uber, Instacart, DoorDash, Walmart) · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** core: [`search_geo`](../search_geo/) (boolean retrieval over an inverted index, WAND pruning, ANN, scatter-gather), [`stream_processing`](../stream_processing/) (per-second spend windows, impression-click joins, watermarks), [`probabilistic`](../probabilistic/) (Count-Min and HyperLogLog, and the sizing arithmetic that says when *not* to use them), [`reliability`](../reliability/) (deadlines, hedging, fallbacks, distributed rate limiting as the model for budget leases); also [`caching`](../caching/), [`partitioning`](../partitioning/), [`messaging`](../messaging/), [`observability`](../observability/), [`security`](../security/), [`api_design`](../api_design/), [`architecture`](../architecture/), [`estimation`](../estimation/)
> **Prerequisite reading:** [`search_geo/inverted_index.hpp`](../search_geo/inverted_index.hpp) (boolean must/should/must_not, WAND), [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp) (`simulate_distributed`: central counter vs static split vs synced local counters), [`probabilistic/cms.hpp`](../probabilistic/cms.hpp) and [`probabilistic/hll.hpp`](../probabilistic/hll.hpp), [`stream_processing/stream.hpp`](../stream_processing/stream.hpp), [`observability/experiments.hpp`](../observability/experiments.hpp); the designs this one plugs into: [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) (counting and billing) and [`29-recommendation-system.md`](29-recommendation-system.md) (the ranking funnel); the companion ML repo's [evals module](https://github.com/aman1117/ml/tree/main/evals) section 10 (calibration)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

An ad server is a recommender with three extra constraints, and each one changes the design.
Every candidate carries money: a bid, and a budget that a thousand machines must not overspend
while they see spend data that is seconds old. The ranking ends in an **auction**, so the model's
predictions are not just an ordering, they set **prices**. And every decision becomes an invoice
line that someone will dispute. Candidates who draw "targeting → ML → highest bid wins" miss the
hard parts: retrieval over millions of boolean targeting specs in a few milliseconds, a pCTR whose
*bias* moves revenue, an overspend bound across a distributed fleet, a frequency cap whose counter
is written after the ad renders, and experiments that lie when both arms share a budget.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: surfaces (feed, search, network), how advertisers pay (CPM, CPC, conversion goals), manual bids vs autobidding, budgets and caps, latency budget | You ask how money flows before drawing boxes |
| 5–10 | Estimates: ad requests/s, candidates per stage, GPUs, index size, spend per second, money per 1% error | "The index fits in RAM, so replicate it"; "money, not machines, is the error budget" |
| 10–15 | API (ad request, signed impression token, campaign edits), data model (campaign hierarchy, index, pacing, caps, served log) | The price travels with the impression |
| 15–22 | High-level design: request path, spend and pacing loop, learning loop, control plane | Three loops with three different clocks |
| 22–40 | Deep dives: retrieval, prediction and calibration, auction, pacing, frequency caps | Options with numbers; the overspend bound; GSP vs VCG worked out |
| 40–45 | Failures, invalid traffic, experiments, cost, evolution | Fail toward fewer ads, never toward overspend; budget-split experiments |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Which inventory: your own feed and search slots, or also third-party sites through an exchange? | Owned inventory means one auction you control; an exchange means first-price bids from external bidders with their own timeouts (variant 1) |
| How do advertisers pay: per impression (CPM), per click (CPC), or per impression optimized for conversions (oCPM)? | Decides which predictions enter the score (pCTR only, or pCTR × pCVR) and *when* spend becomes known (at the impression, or at a click minutes later) |
| Do advertisers bid manually, or set a budget and goal and let the platform bid (autobidding)? | With autobidding, most of the auction is your own bidding agents competing; pacing and bidding merge into one controller |
| Budget granularity and overspend policy? | Daily and lifetime budgets per campaign; who pays for over-delivery decides how hard the bound must be |
| Frequency caps: granularity and strictness? | "3 per user per ad set per day" as best effort, or contractual ("exactly one launch-day impression"), decides whether the cap check sits on the critical path |
| How does the host page wait for ads? | The feed or search service calls the ad server in parallel with organic ranking and waits about 100 ms; a late response is an empty slot, which is lost revenue |
| Privacy and policy constraints? | Consent, minimum audience sizes, restricted targeting for sensitive categories: they shape both targeting and logging |

One ad, three price tags: 1,000 impressions, 20 clicks (CTR 2%) and 1 sale (CVR 5% of clicks) earn
\$10 at a CPM of \$10, at a CPC of \$0.50, or at \$10 per sale. pCTR and pCVR are the *predicted* rates.
Whatever the billing, ads are compared by **eCPM**, the expected revenue per 1,000 impressions: here 2% ×
\$0.50 × 1,000 = \$10.

**Functional requirements**

1. Given an ad request (user, context, k slots), return up to k ads with creative, a signed
   impression token and the price, within the latency budget.
2. Targeting: location, age, language, device, interests, custom audiences (advertiser customer
   lists, retargeting, lookalikes), contextual keywords or topics, placements, schedules, exclusions.
3. Predict pCTR (and pCVR for conversion objectives), run an auction with quality, reserves and
   prices.
4. Enforce daily and lifetime budgets with smooth pacing over the day and a bounded overspend.
5. Enforce frequency caps per (user, ad set, window).
6. Log served, viewable impressions, clicks and conversions; billing and reporting through
   [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md).
7. Campaign edits take effect fast: a pause within 10 s, other edits within a minute.
8. Every change to models, auction rules or pacing ships behind an experiment.

**Non-functional requirements**

| Property | Target | Why |
|---|---|---|
| Ad decision latency | p99 ≤ 100 ms at the ad server, p50 ~40 ms | The host page renders without the ad after its deadline |
| Availability | 99.99% of requests get a valid response, possibly with zero ads | An ad error must never break the page; "no ads" is the fallback |
| Overspend | ≤ 1% of the daily budget for 99% of campaigns | Advertisers are not billed above their budget limits, so overspend is revenue given away |
| Pacing accuracy | Spend within ±5% of the target curve per hour for paced campaigns | Under-delivery is lost revenue and a churned advertiser |
| Frequency-cap violations | < 0.1% of capped impressions exceed the cap | Strict caps are contractual |
| Campaign freshness | Pause effective p99 < 10 s; other edits < 60 s | A paused ad that keeps serving is an advertiser escalation |
| Billing correctness | Exact after the T+1 close | Owned by the click aggregator; this system must log what it needs |

**Out of scope (say it):** the advertiser UI and creative upload (creative review appears only as
a policy hook), the click-counting pipeline ([`18-ad-click-aggregator.md`](18-ad-click-aggregator.md)),
conversion attribution, the fraud model itself ([`38-fraud-detection.md`](38-fraud-detection.md)),
and the CDN that delivers creative assets.

---

## 2. Back-of-the-envelope estimates

**Assumptions (state them, they are the knobs):** 1B DAU; 40 ad requests per DAU per day (each
feed page or search result page with ad slots); 1.25 ads shown per request on average (pages with
several slots, fill below 100%); peak = 2x average (as in
[`18-ad-click-aggregator.md`](18-ad-click-aggregator.md)); 1M advertisers, 5M active ad sets (the
unit that carries targeting, bid and cap), 10M active ads (creatives); CTR 2%; average
CPC-equivalent \$0.50.

```math
\frac{10^9 \times 40}{86{,}400\ \text{s}} = \frac{4\times10^{10}}{86{,}400} \approx 463\text{k req/s avg};\quad \times 2 \approx 926\text{k req/s peak}
```

| Quantity | Computation | Result |
|---|---|---|
| Impressions | 4 × 10¹⁰ × 1.25 = 5 × 10¹⁰/day ÷ 86,400 | **579k/s avg, 1.16M/s peak** (the input of the click aggregator) |
| Clicks | 2% of 5 × 10¹⁰ = 10⁹/day ÷ 86,400 | **11.6k/s avg, 23.1k/s peak** |
| Revenue | 10⁹ clicks × \$0.50 | **\$500M/day ≈ \$15B/month**; \$500M ÷ 4 × 10⁷ thousand requests = **\$12.50 per 1,000 ad requests** |
| Spend rate | \$500M ÷ 86,400 s | **\$5,800/s avg, ~\$11.6k/s peak** |
| Funnel | 5M ad sets → targeting match (10⁴ median, up to ~5 × 10⁵ for broad targets) → top 2,000 by a cheap bound → light ranker → 200 → heavy ranker → 1–3 winners | per request |
| Light ranker | 926k × 2,000 = 1.85 × 10⁹ scores/s × 20 kFLOP (small MLP, assumed) | 37 TFLOP/s |
| Leaf CPU per request | ~1 ms index work (assumed) + 2,000 × 20 kFLOP = 40 MFLOP at ~30 GFLOP/s per core ≈ 1.3 ms | **≈ 2.3 core-ms** |
| Leaf fleet | 926k × 2.3 ms = 2,130 cores busy; ÷ 0.6 utilization | 3,550 vCPU = **~111 boxes of 32 vCPU** |
| Heavy ranker | 926k × 200 = 1.85 × 10⁸ scores/s × 0.1 GFLOP = 18.5 PFLOP/s ÷ 200 TFLOP/s effective per GPU = 93; ÷ 0.6 | **~155 GPUs** |
| User features | 926k × 10 KB | **9.3 GB/s** from the online store, one read per request |
| Ad features fetched remotely | 926k × 2,000 × 500 B | 926 GB/s: impossible, so replicate the 10M × 500 B = **5 GB** in-process |
| Targeting index | 5M ad sets × ~40 terms = 2 × 10⁸ postings × 4 B = 0.8 GB, plus ~5 GB of expressions and ad metadata | **~6 GB: fits in RAM, replicate it** |
| Campaign edits | 1M advertisers × 10 edits/day = 10⁷/day ÷ 86,400 | **116/s avg**, plus ~5M budget-state flips per day |
| Frequency-cap state | 1B users × ~30 capped ad sets seen per day × 8 B | **~240 GB** payload (~1.3 TB of provisioned RAM with overhead, replicas and headroom, 6.5); writes ≈ 926k reserves + 1.16M confirms = **~2.1M/s peak** |
| Served log | 5 × 10¹⁰ × 300 B | **15 TB/day raw**, ~3 TB/day compressed |
| Training examples | all 10⁹ clicks + 10% of 4.9 × 10¹⁰ non-clicks = 5.9 × 10⁹ rows × 2 KB | **11.8 TB/day** |

**So what**

1. **The index and the ad-side features fit in RAM (~11 GB).** Replicate them on every leaf and
   GPU host; the only per-request network reads are the per-user ones (features, audiences and
   cap counters, ~10 KB, one RPC per store).
2. **Money, not machines, is the error budget.** 1% of requests timing out with no ad = 1% ×
   \$500M = **\$5M/day**; 1% platform-wide overspend = \$5M/day given away; a 10% pCTR bias moves
   prices. Infrastructure is ~\$1.2M per *month* (section 11). Spend on headroom and correctness.
3. **Pacing is blind for 10–20 s.** At \$11.6k/s, roughly \$100–200k of platform spend is in
   flight and unseen by pacing at any instant. Overspend control is about the tail of campaigns
   that are near their budget, not about the average.
4. **The heavy ranker's 200 candidates set the GPU bill; the light ranker's recall sets the
   revenue.** Measure both (section 6.1).

---

## 3. API design

**Ad request** (internal gRPC from the feed or search service; the caller passes its remaining
deadline):

```protobuf
message AdRequest {
  string request_id = 1;              // dedup and log join key
  string user_id = 2;                 // or a consented first-party id; empty without consent
  Context ctx = 3;                    // surface, country, language, device, app version, query or page topics
  repeated Slot slots = 4;            // positions and allowed formats
  int32 deadline_ms = 5;              // e.g. 90: the caller's remaining budget
  repeated string experiment_ids = 6;
}
message AdResponse {
  repeated AdSlotFill fills = 1;      // may be empty: never an error to the host page
  bool degraded = 2;                  // a fallback stage ran (logged and monitored)
}
message AdSlotFill {
  int32 slot = 1;
  int64 ad_id = 2;
  string creative_url = 3;            // CDN asset, rendered by the client
  string imp_token = 4;               // signed impression token, see below
}
```

**The signed impression token** fixes the price at auction time and carries it to every later
event:

```json
{"imp": "imp_9Qx2", "ad": 88213, "as": 4411, "cmp": 9001, "bill": "cpc",
 "price_micros": 1333000, "pctr": 0.030, "ts": 1795011100, "region": "us-east", "kid": "k7"}
```

It is `base64url(payload).HMAC-SHA256(payload)`, the signing pattern of
[`api_design/webhooks.hpp`](../api_design/webhooks.hpp), with a key id for rotation. The click
tracker of [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) charges `price_micros` without
calling back into the ad server, and a forged or replayed click fails the signature or the
dedup on `imp`.

**Event beacons** (public, per-IP rate limited): `GET /i?t=<imp_token>&v=1` for a *viewable*
impression (the industry standard for display is 50% of pixels on screen for at least one
second), and `GET /c?t=<imp_token>&r=<url>` for the click redirect owned by the aggregator.

**Campaign management** (advertiser API, OAuth, idempotency keys from
[`api_design/idempotency.hpp`](../api_design/idempotency.hpp)):

```http
PATCH /v1/adsets/4411
Idempotency-Key: 2b7e1c0a-5d1f-4c8e-9a3b-7f6e5d4c3b2a
{"status": "paused"}

200 OK
{"id": 4411, "status": "paused", "version": 118}
```

`GET /v1/adsets/4411/serving_status` returns `{"config_version": 118, "serving_version": 118,
"serving": false}`: the serving fleet reports the version it applied, so "is my pause live?" is a
query, not a support ticket. Budget edits (`PATCH /v1/campaigns/{id}` with
`daily_budget_micros`) are versioned the same way.

**Errors.** The ad request never fails the host page: on deadline or internal error it returns
empty fills with `degraded = true`. Management APIs return 409 on a stale `version` (optimistic
concurrency), 429 per advertiser token bucket ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)).

---

## 4. Data model and storage choice

```text
advertiser   (SQL, sharded by advertiser_id)  advertiser_id, billing account, currency, status, policy flags
campaign     (SQL)                            campaign_id, advertiser_id, objective, daily_budget_micros,
                                              lifetime_budget_micros, start, end, bid_strategy (manual | target_cpa | max_conversions)
ad_set       (SQL)                            ad_set_id, campaign_id, targeting (boolean expression), bid_micros,
                                              billing_event (cpm | cpc), freq_cap {n, window}, schedule, version
ad           (SQL)                            ad_id, ad_set_id, creative_id, review_status, landing_url
targeting_index (in RAM, every leaf)          conjunction postings by (attribute = value), grouped by conjunction size;
                                              ad features (5 GB); kill list of paused and exhausted ad sets
audience_membership (KV by user_id)           user_id -> [audience_id], ~200 ids (customer lists, retargeting, lookalikes)
user_state   (SSD KV by user_id)              features, recent ad interactions, embeddings
freq_cap     (RAM KV by user_id)              user_id -> [(ad_set_hash32, day, count, pending)]
pacing_state (pacing service by campaign)     target curve, spend_so_far, multiplier lambda, throttle p, outstanding leases
served_log   (Kafka -> lakehouse)             imp_id, request_id, user_hash, ad_id, ad_set_id, slot, price_micros,
                                              runner_up_score, reserve, pctr, pcvr, model_version, auction_version,
                                              experiment_ids, degraded, ts
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Targeting match + light ranking | 926k req/s | in-process | Replicated RAM index, rebuilt from CDC |
| User state, audiences, cap counters | 926k req/s, one batched read per store | `user_id` | SSD KV (features), RAM KV (caps), co-partitioned by `user_id` |
| Heavy ranking | 1.85 × 10⁸ items/s | GPU service | Ad-side embeddings cached on the GPU hosts |
| Pacing checks | 926k × 2,000 = 1.85 × 10⁹ lookups/s, all local | `ad_set_id` | In-process table, 5M × 8 B = 40 MB, refreshed every ~10 s |
| Cap reserve and confirm | ~2.1M writes/s | `user_id` | RAM KV, ~25 shards × 2 replicas |
| Campaign edits | ~116/s, bursty | `ad_set_id` | SQL → CDC → Kafka → leaves |
| Served, impression, click logs | 1.16M/s + 23k/s | `user_hash` partition | Kafka, then Parquet (shared with the aggregator) |

**Why these choices.** The campaign hierarchy is relational, small and write-light: SQL with CDC
([`architecture`](../architecture/) section 8). Serving never queries it; it reads a compiled,
versioned snapshot replicated into every leaf, so a campaign-DB outage freezes edits but not
delivery (static stability). Per-user state is the only remote read, and each per-user store is
partitioned by `user_id` so the mixer makes exactly one RPC per store. The served log is the
system's contract with billing, training and disputes: everything that set a price (both scores,
the reserve, model and auction versions) is in it, because you cannot reconstruct an auction
later.

---

## 5. High-level design

```mermaid
flowchart LR
    CL["Client app"] --> HOST["Host service<br/>feed or search"]
    HOST --> MIX["Ad mixer<br/>stateless, 100 ms deadline"]
    MIX --> IVT["Pre-bid IVT filter<br/>IP, device, UA, velocity"]
    MIX --> US[("User state<br/>features, audiences")]
    MIX --> FC[("Frequency caps<br/>RAM KV by user")]
    MIX --> LEAF["Ad leaves<br/>targeting index,<br/>light ranker"]
    MIX --> HR["Heavy ranker<br/>GPU, pCTR and pCVR"]
    MIX --> AUC["Auction<br/>quality, reserves, prices"]
    MIX -->|"served log"| K["Kafka<br/>served, impressions, clicks"]
    CL -->|"viewable beacon, click"| TRK["Trackers<br/>see 18"]
    TRK --> K
    K -->|"confirm reservations"| FC
    K --> SP["Spend stream job<br/>1 s windows by campaign"]
    SP --> PACE["Pacing service<br/>controllers, leases"]
    PACE -->|"multipliers, throttles"| MIX
    K --> AGG["Aggregator and billing<br/>see 18"]
    K --> LJ["Label join<br/>imp to click to conversion"]
    LJ --> TR["Training<br/>pCTR, pCVR, calibration"]
    TR --> HR
    DB[("Campaign DB")] -->|"CDC"| IDX["Index builder<br/>snapshot + deltas + kill list"]
    IDX --> LEAF
```

Four loops share this picture, each on its own clock:

- **Request path (milliseconds).** Mixer → pre-bid invalid-traffic filter → one batched read of
  user state, audiences and cap counters → one leaf (targeting match, pacing and cap filters,
  pruning, light ranker) → heavy ranker on 200 → auction → response with signed tokens; the
  served rows go to Kafka asynchronously.
- **Spend loop (seconds).** Impression beacons and clicks land in Kafka; a stream job sums spend
  per campaign in 1-second event-time windows ([`stream_processing/stream.hpp`](../stream_processing/stream.hpp)
  `TumblingWindows` with a short watermark: how long a window waits for late events); the pacing service
  compares spend with each
  campaign's target curve and pushes multiplier deltas to every mixer every ~10 s.
- **Learning loop (minutes to hours).** A windowed join of served rows with clicks and
  conversions on `imp_id` (the Photon shape, as in [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md))
  produces training examples; models retrain incrementally and are recalibrated per segment.
- **Control plane (seconds to minutes).** Campaign edits flow by CDC to the index builder; pauses
  and budget exhaustion travel on a separate small kill-list topic that leaves apply first.

**Critical path: one ad request**

```mermaid
sequenceDiagram
    participant H as Host service
    participant M as Ad mixer
    participant S as User state and caps
    participant L as Ad leaf
    participant G as Heavy ranker
    participant K as Served log
    H->>M: AdRequest, 2 slots, deadline 90 ms
    M->>M: pre-bid IVT check on IP, device, user agent
    M->>S: one batched read: features, audiences, cap counters
    S-->>M: about 10 KB in 5 ms
    M->>L: user attributes, audiences, capped ad sets
    L->>L: conjunction match, kill list, pacing throttle, caps
    L->>L: prune to 2,000 by bid x prior CTR x lambda, light ranker
    L-->>M: top 200 with light scores
    M->>G: user context once plus 200 ads
    G-->>M: calibrated pCTR, pCVR, p hide
    M->>M: score, reserve, rank, second-price prices
    M-->>H: 2 fills with signed impression tokens
    M-)S: reserve cap slots, async
    M-)K: served rows with prices, runner-up scores, versions
```

**Latency budget (p99 100 ms):** request parsing and IVT 3 ms · user state, audiences and caps
10 ms · leaf (match, filters, light ranker) 25 ms deadline, hedged after its p95 · heavy ranker
30 ms deadline · auction, pacing and creative assembly 5 ms · serialization and network 12 ms ·
~15 ms slack. Logging and cap reservations are asynchronous: 0 ms. Each stage that misses its
deadline degrades instead of waiting (section 8).

**Critical path: impression, click, billing and pacing**

```mermaid
sequenceDiagram
    participant C as Client
    participant T as Trackers
    participant K as Kafka
    participant F as Frequency caps
    participant J as Spend job
    participant P as Pacing service
    participant A as Aggregator and billing
    C->>T: viewable beacon for imp_9Qx2
    T->>T: verify token, dedup on imp id
    T->>K: impression event at event time t0
    K->>F: confirm the pending cap reservation
    K->>J: CPM spend, or expected CPC cost pCTR x price
    J->>P: spend per campaign, 1 s windows
    P->>P: compare with target curve, update lambda, grant leases
    P-->>K: pacing deltas every 10 s, fanned out to mixers
    C->>T: click on imp_9Qx2 three minutes later
    T->>K: click event, charge price from the token
    K->>J: replace expected cost with actual click cost
    K->>A: dedup, invalid-traffic rules, rollups, T+1 billing
    Note over A,P: T+1 invalid-click refunds credit the advertiser invoice, not yesterday's pacing
```

---

## 6. Deep dives

### 6.1 Retrieval: matching a user against millions of targeting expressions

An ad set's targeting is a boolean expression, for example
`geo ∈ {US-CA, US-WA} ∧ age ∈ [25, 44] ∧ (interest:running ∨ interest:cycling) ∧ ¬ audience:existing_customers`.
The request is an *assignment*: this user is in US-CA, is 31, has ~300 interests and ~200
audience memberships. Retrieval must find every expression the assignment satisfies. It is search
turned inside out: the "documents" are queries, and the "query" is a bag of attribute values.
(∈ means "is one of", ∧ "and", ∨ "or", ¬ "not".) An index wants plain lists where *every* term must
hold, called conjunctions, so the "or" is multiplied out into alternatives (disjunctive normal form,
**DNF**): the example becomes two conjunctions, one with `interest:running` and one with
`interest:cycling`, and one full match is enough.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Scan every ad set | Evaluate 5M expressions per request | Trivial, exact | 5M × ~100 ns = 0.5 s of CPU per request | ≤ 10⁴ ad sets |
| Inverted index per attribute, intersect | Postings per `attr=value`; AND by intersection ([`search_geo/inverted_index.hpp`](../search_geo/inverted_index.hpp)) | Standard machinery | `geo=US` has millions of postings; OR across attributes and NOT are awkward; huge merges per request | Simple targeting |
| **Conjunction (boolean-expression) index** | Expressions in DNF; each conjunction indexed under its terms and grouped by size K; a conjunction matches when the request hits all K of its terms; `∉` terms are negative postings that veto | Touches only the postings of the user's own attribute values; exact | DNF expansion of complex specs; build complexity | **Hard constraints: geo, age, language, placement, schedule, exclusions** |
| User-side audience expansion | Read the user's ~200 audience ids, look up ad sets by audience id | 10⁵+ advertiser lists become ~200 key lookups | A membership store per user; list freshness | **Customer lists, retargeting, lookalikes** |
| Two-tower embeddings + ANN | User tower vs ad-set tower, top-k by dot product ([`search_geo/vector_search.hpp`](../search_geo/vector_search.hpp)) | Finds relevant ads for broad or automated targeting | Approximate; hard constraints still apply after | **Broad and automated campaigns** |

**Choice:** the union of the conjunction index (hard constraints), audience expansion and ANN
for broad-targeting ad sets, then one filter pass (kill list, pacing throttle, frequency caps,
advertiser block lists, policy), then **prune to the top 2,000 by an upper bound** on the auction
score: bid × the ad set's historical CTR × its pacing multiplier λ. Postings are sorted by that
bound, so a top-k heap with WAND-style early termination skips any posting whose maximum possible
score cannot enter the top 2,000: the same idea [`search_geo/inverted_index.hpp`](../search_geo/inverted_index.hpp)
applies to BM25.

**Why prune with a bound and not the model.** The eligible set is ~10⁴ for a median request but
~5 × 10⁵ for broad targets; light-ranking 5 × 10⁵ candidates at 20 kFLOP is 10 GFLOP, ~330 ms of
one core. Measure what pruning costs: on 0.1% of requests run both rankers on the full eligible
set and count auctions whose winner was pruned (**auction recall**, target > 99%).

**Index lifecycle.** The leaf holds a ~6 GB compiled snapshot. CDC deltas (116 edits/s) are
applied in place, each guarded by the ad set's `version` so a reordered delta never rolls an ad
set back. Pauses and budget exhaustion travel on a separate **kill list** topic, checked first on
every request, so a slow snapshot rebuild never delays a pause. Every few hours a fresh snapshot
compacts the deltas. **Replicate, do not shard:** 111 leaves each hold everything, and a request
goes to one leaf with a hedged backup after the p95 ([`reliability/resilience.hpp`](../reliability/resilience.hpp)
`simulate_hedging`). Only when the index outgrows RAM do you document-partition by ad set and
scatter-gather, and then the slowest shard sets the latency: with $n$ shards that are each slow with
probability $p$, $P(\text{slow}) = 1 - (1 - p)^n$
([`search_geo/distributed_search.hpp`](../search_geo/distributed_search.hpp)).

### 6.2 pCTR and pCVR in the request path: features, latency, calibration

The ranking score needs an expected value per impression: for CPC ads, eCPM = bid × pCTR × 1,000;
for conversion goals, bid per conversion × pCTR × pCVR × 1,000. These numbers do more than order
the ads: they set **prices** (section 6.3) and **pacing** (6.4), so their bias is money.

**Feature fetch plan.** Context features arrive in the request. User features are one batched
10 KB read (5 ms p99). Ad features (CTR in the last hour, creative embeddings, advertiser history:
5 GB) live in-process on every leaf and GPU host, updated from a stream. User-by-ad cross
features ("has this user clicked this advertiser in 30 days?") are computed in the ranker from
the user's recent-interaction list, which is part of the 10 KB. Nothing is fetched per candidate.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Heavy model on every eligible ad | One GPU model on 10⁴–10⁵ candidates | Best quality | 10⁴ × 0.1 GFLOP = 1 TFLOP per request | Never |
| **Cascade: light CPU model on 2,000, heavy GPU model on 200** | The light ranker is distilled from the heavy one | Heavy compute only where the auction is decided | The light ranker can prune a winner; two models to calibrate | **Default** |
| Precompute user × ad scores | Batch scoring offline | No online model | 10⁹ users × 10⁷ ads = 10¹⁶ pairs; stale context | Never at this scale |
| Cache scores per (user, ad) for minutes | Reuse within a session | Saves repeat scoring for pagination | Stale context | Next pages of the same session |

The heavy model is DLRM-style: embeddings for sparse ids (user, ad, advertiser, placement) plus
dense features into MLP towers with several heads (pCTR, pCVR, p(hide)). The user side is computed
once per request and shared across the 200 ads, the same trick as the heavy ranker of
[`29-recommendation-system.md`](29-recommendation-system.md) section 6.2.

**Calibration is a pricing requirement.** In a second-price auction the winner pays the next score
divided by *its own* pCTR (section 6.3), so if ad $i$'s pCTR is overpredicted by 20%, its price
per click drops by 17% (with the numbers of 6.3: 0.090 / 0.05 = \$1.80, but 0.090 / 0.06 = \$1.50) *and*
it wins auctions it should lose: the platform earns
less and shows worse ads. A uniform bias across all ads barely changes the order, but a
*segment* bias (new ads, one country, one surface) moves money between advertisers. So:

- Correct for negative downsampling. Trained with negatives kept at rate $w$, a predicted $p'$
  maps back to $p = p' / (p' + (1 - p')/w)$ (He et al., ADKDD 2014; worked example in
  [`29-recommendation-system.md`](29-recommendation-system.md) section 6.2).
- Fit a per-segment calibration layer (isotonic or Platt) hourly on fresh labels, and monitor the
  predicted/observed ratio per segment (surface, country, ad age, vertical) with an SLO of
  0.95–1.05. Reliability diagrams and expected calibration error are in the ML repo's
  [evals module](https://github.com/aman1117/ml/tree/main/evals) section 10.

**Delayed conversions bias pCVR.** Conversions arrive hours to days after the click; training on
recent data counts not-yet-converted clicks as negatives, underpredicts pCVR and starves
conversion campaigns. Either wait for a maturity window, or model the delay jointly with the
conversion (Chapelle, KDD 2014). It is the same label-delay problem a fraud model faces with
chargebacks ([`38-fraud-detection.md`](38-fraud-detection.md)).

**Freshness and cold start.** CTRs drift with new creatives and events: train incrementally every
hour, as Google described with online FTRL-Proximal training (McMahan et al., KDD 2013). A new ad
starts from a prior built from its advertiser and creative features, plus a small, logged
exploration boost so it collects its first clicks.

**Deadline fallback.** If the heavy ranker misses its 30 ms deadline, the auction runs on the light
ranker's calibrated scores and the row is logged `degraded`; the request never waits. Because
prices are a function of whichever scores ran, the served log stores every score used and the
runner-up score: a billing dispute is answered from the log, not by re-running a model that has
since changed.

### 6.3 The auction: GSP vs VCG vs first-price, reserves and quality

**Setup.** Ad $i$ bids $b_i$ per click and has predicted CTR $q_i$; slot $k$ has a position factor
$\alpha_k$ (expected clicks = $q_i \alpha_k$). Rank by score $s_i = b_i q_i$ (plus a quality term,
below). Three ads, two slots, $\alpha_1 = 1$, $\alpha_2 = 0.5$:

| Ad | Bid per click | pCTR | Score $b_i q_i$ |
|---|---|---|---|
| A | \$2.00 | 0.05 | 0.100 |
| B | \$3.00 | 0.03 | 0.090 |
| C | \$1.00 | 0.04 | 0.040 |

A takes slot 1, B slot 2, C loses. Prices at these same bids:

- **GSP** (pay the next score divided by your own pCTR, the smallest bid that keeps your slot): A pays
  0.090 / 0.05 = \$1.80 per click, B pays 0.040 / 0.03 = \$1.33. Expected revenue per page =
  0.05 × 1 × 1.80 + 0.03 × 0.5 × 1.33 = 0.090 + 0.020 = \$0.110.
- **VCG** (pay the value you take from the others: what they would get without you, minus what they get
  with you): without B, C would get slot 2, worth
  $1.00 \times 0.04 \times 0.5 = 0.020$, so B pays 0.020 in total (\$1.33 per click, the same as
  GSP for the last slot). Without A, the others would get $3 \times 0.03 \times 1 + 0.020 = 0.110$;
  with A they get $3 \times 0.03 \times 0.5 = 0.045$; A pays $0.110 - 0.045 = 0.065$, i.e.
  \$1.30 per click. Revenue \$0.085.
- **First-price** (pay your bid): 0.05 × 2.00 + 0.015 × 3.00 = \$0.145, at these bids.

Revenue at *the same bids* is the wrong comparison, because bidders respond to the format. Under
VCG, bidding your true value is a dominant strategy, the best choice whatever the others do. Your bid
decides *what* you win, not *what you pay*: bidding above your value only adds wins that cost more than
they are worth, and bidding below it only loses wins that were worth their price. Under GSP it is not:
if A's value is
\$2.00, slot 1 gives A a surplus of $0.05 \times (2.00 - 1.80) = 0.010$, but dropping to slot 2
(price 0.040 / 0.05 = \$0.80) gives $0.05 \times 0.5 \times (2.00 - 0.80) = 0.030$, so A shades
its bid (bids less than its value). Edelman, Ostrovsky and Schwarz (2007) showed GSP has an equilibrium
(bids that nobody wants to change alone) whose payments equal
VCG's; under first-price everyone shades below value. Under the textbook assumptions revenue is
roughly equivalent; what really differs is **bidder complexity, price stability and
explainability**.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| GSP | Rank by score; pay the next score ÷ own pCTR | Simple per-click prices; long history in search ads | Not truthful: every bidder (or autobidder) must shade | Position auctions with manual bids |
| VCG | Pay your externality on the others | Truthful for one-dimensional values; generalizes to mixed slots and formats | Harder to explain; prices lower at equal bids; weaker against shill bidding | Mixed formats in one auction; Meta has described a VCG-based ads auction |
| First-price | Pay your bid | Transparent; safe across layered exchanges where second-price floors were gamed | Bidders must learn to shade; bids are volatile | Exchanges: Google Ad Manager moved to a unified first-price auction in 2019 |

**Reserve prices.** A reserve $r$ applies to the score: an ad is eligible only if $s_i \ge r$,
and the last winner pays $\max(s_{\text{next}}, r) / q_i$. With one eligible bidder the reserve
*is* the price: reserves earn their revenue in thin auctions. Example: one bidder whose value is equally
likely anywhere between \$0 and \$1 accepts a reserve $r$ with probability $1 - r$, so it earns
$r(1 - r)$ on average, most at $r$ = \$0.50. Myerson's optimal reserve depends
on the value distribution, not on the number of bidders; Ostrovsky and Schwarz's field experiment
at Yahoo found that theory-based reserves raised search-ad revenue. Set reserves per segment
(query class, surface, country), learned from logged bid distributions, and expect advertisers to
notice: a reserve change is a pricing change and goes through an experiment (section 10).

**Quality.** The score adds user experience:
$s_i = b_i q_i (\times \text{pCVR}) + \beta \cdot \text{quality}_i - \gamma \cdot p(\text{hide})_i$,
with weights $\beta$ and $\gamma$. Meta publicly describes its auction's total value
as bid × estimated action rate + ad quality, and Google's Ad Rank includes quality and thresholds:
a low-quality ad does not show even when it would pay. The weights trade short-term revenue for
long-term ad blindness; measure them with long-term holdouts, not a one-week A/B test.

**Choice:** for owned inventory with mixed formats and mostly autobid campaigns, a
second-price (VCG-style) auction on a quality-adjusted score with per-segment reserves. With
autobidding the platform bids for the advertiser; a truthful auction lets the autobidder bid
`value × λ` (λ from pacing, 6.4) without modelling competitors. For an exchange with external
bidders, first-price (variant 1). For CPC ads the price is per click; for oCPM ads the platform
charges per impression an amount derived from the same second-price logic on expected value.

### 6.4 Budget pacing across a distributed fleet

**The problem.** A campaign has budget $B$ per day. About 1,000 mixers decide independently,
926k times a second in total. Spend becomes visible to pacing only after the stream lag $L$
(10–20 s) and reaches the mixers after the propagation interval $S$ (10 s); CPC spend arrives at
click time, minutes after the impression. Two failure modes: spend too fast (budget gone by 10:00,
missing the cheaper evening traffic, and overshooting at exhaustion), or too slowly
(under-delivery).

**Target curve.** Spend should follow the campaign's *forecast traffic*, not the clock:
$\text{target}(t) = B \cdot F(t)$, where $F(t)$ is the forecast share of the campaign's eligible
traffic seen by time $t$ (from yesterday's per-minute eligible-request counts). Every $\Delta =$
10 s a PI controller nudges a pacing multiplier. Write it in **velocity (incremental) form** on
$\log \lambda$, so the multiplier itself is the controller's only state. The error $e_t$ is how far spend
is behind the target, as a share of the budget; $k_p$ and $k_i$ are tuning constants (gains);
clip($x$, $a$, $b$) keeps $x$ between $a$ and $b$:

```math
e_t = \frac{\text{target}(t) - \text{spend}(t)}{B}, \qquad
\lambda_{t+1} = \mathrm{clip}\!\left(\lambda_t \cdot \exp\!\big(k_p\,(e_t - e_{t-1}) + k_i\, e_t\big),\ \lambda_{\min},\ 1\right)
```

```cpp
double pacing_step(double lambda, double e, double e_prev, double kp, double ki, double lambda_min) {
    const double u = std::log(lambda) + kp * (e - e_prev) + ki * e;  // P: change in error, I: error
    return std::clamp(std::exp(u), lambda_min, 1.0);  // clipping the state is the anti-windup
}
```

Example with $k_p = 2$, $k_i = 1$ and $\lambda = 0.50$. Spend falls 2% of the budget behind:
$\lambda = 0.50 \times e^{2 \times 0.02 + 0.02} = 0.531$, so the campaign bids more. Ten seconds later it is
only 1% behind: $\lambda = 0.531 \times e^{2 \times (-0.01) + 0.01} = 0.526$, it is catching up and eases off.

$k_i e_t$ is the integral action (each step adds a correction proportional to the current error,
so a steady underspend keeps raising $\lambda$), and $k_p (e_t - e_{t-1})$ is the proportional
action expressed as an increment. Because there is no separate error sum, clipping $\lambda$ is
all the anti-windup needed: a campaign pinned at $\lambda = 1$ for an hour resumes from 1 the
moment it starts overspending, instead of first unwinding an hour of accumulated error. (The
positional form, $\log \lambda_{t+1} = \log \lambda_0 + k_p e_t + k_i \sum_{j \le t} e_j$ (add up all the
steps, with $e_{-1} = 0$: the changes in error cancel except the last), is equivalent until a clip
binds; it then needs explicit anti-windup: freeze the sum while $\lambda$ is at a limit. Do not
combine a multiplicative update with a summed error, which integrates twice and oscillates.)

A campaign that stays at $\lambda = 1$ and still underspends is not budget-constrained: its bid
or targeting is the limit, and the dashboard should say so. When the budget *is* the limit, a dollar
spent in one auction is missing in another, so it must bring at least $1 + \mu$ dollars of value. The best
bid is therefore $v/(1 + \mu)$ instead of the value $v$, which is what $\lambda = 1/(1 + \mu)$ does.
Economists call $\mu$, the gain from one more dollar of budget, the budget's dual (or shadow) price.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| No pacing (as fast as possible) | Serve whenever eligible | Maximum early delivery | Budget gone in hours; large overspend at exhaustion | Opt-in "accelerated" delivery only |
| Probabilistic throttling | The campaign enters a fraction $p$ of eligible auctions (LinkedIn, KDD 2014) | Works with any auction; the advertiser's bid is untouched | Random participation skips cheap, high-value opportunities as often as bad ones | Manual bids, fixed-price and CPM-guaranteed buys |
| **Bid modification (pacing multiplier λ)** | Bid `value × λ`; λ chosen so spend tracks the target | Buys the cheapest value per dollar first; optimal for a budget-constrained bidder in a second-price auction (above) | Moves prices for everyone; multipliers interact (pacing equilibria); oscillates if gains are too high | **Autobid campaigns, the default** |
| Central approval per auction | A budget service approves each win | Exact | 926k RPC/s to a stateful service on the critical path | Never |
| **Budget leases near exhaustion** | Each mixer holds a slice of the remaining budget and spends it locally | Hard bound on impression overspend | Stranded slices cause under-delivery | **The last few minutes of a budget** |

**The overspend bound.** This is the distributed rate-limiting problem of
[`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp) (`simulate_distributed`): local
counters synchronized every $S$ seconds overshoot by up to nodes × rate × $S$. For a campaign
spending at $r$ dollars per second fleet-wide, the fleet keeps serving for about $L + S$ after
the budget is truly gone:

```math
\text{overspend} \approx r\,(L + S)
```

- A large campaign at \$432k/day spends 432,000 ÷ 86,400 = \$5/s; with $L + S$ = 15 + 10 = 25 s the
  overspend is \$125, **0.03%** of budget. Fine.
- A \$100/day campaign paced evenly spends \$0.0012/s: overspend 3 cents. Fine.
- The dangerous case: a \$100 campaign with broad targeting and a high bid spending unpaced at
  \$1/s (2,000 impressions/s at a \$0.50 CPM): \$1/s × 25 s = \$25, **25%** over. Pacing alone
  cannot see it in time.

So: (1) pacing caps each campaign's rate relative to its remaining budget; (2) when the remaining
budget $R \lt 3r(L + S)$, three times what the blind window can spend (the 3 is a safety factor), the
campaign switches to **lease mode**: the pacing service
grants each mixer serving it a slice of $R / (2 \times \text{active mixers})$, spent locally and
renewed on request, with unspent slices expiring after 30 s. Outstanding slices never exceed
$R$, so impression overspend is zero by construction; the price is under-delivery from stranded
slices, which lapse back within 30 s. Lease RPCs happen only for campaigns in their final minutes:
at most ~5M exhaustions a day (~58 per second), each with a few hundred lease calls, not 926k/s.

**CPC liability.** For CPC billing, spend arrives when the click does. A campaign stopped at 100%
still owes clicks on the impressions it served in the last minutes. Book the **expected cost**
($\text{pCTR} \times \text{price}$) as provisional spend at impression time and replace it with the
actual cost when the click arrives or the attribution window closes. The stop then happens on
expected spend, and the residual overspend is the calibration error on that liability, which is
one more reason calibration is an SLO (6.2).

**Policy.** Platforms bound what they bill rather than what they serve: Google Ads documents that
a campaign may spend up to twice its average daily budget on a given day but is not charged more
than 30.4 times that budget in a month. Whatever the policy, overspend beyond the billable amount
is impressions given away: 1% platform-wide is \$5M/day. Under-delivery is also lost revenue.
Report both per campaign.

**Multi-region.** Budgets are global, requests are regional. Split each campaign's remaining
budget across regions in proportion to forecast traffic, run the controllers per region on their
slice, and rebalance every minute. No cross-region call ever sits on the request path.

### 6.5 Frequency capping at scale

"At most 3 impressions per user per ad set per day." The counter is read on the request path
(926k/s) but the event it counts, a viewable impression, is a client beacon that arrives seconds
later, or never (an ad served below the fold that the user never scrolled to).

**When to count:**

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| At serve | Increment when the ad server returns the ad | No race with the next request | Counts ads never seen: the user's cap is consumed by invisible impressions, so under-delivery | Strict caps only |
| At the viewable beacon | Increment on the beacon | Counts what the user saw | Beacon lag (seconds, p99 tens of seconds) plus overlapping requests overshoot | Best-effort caps on slow surfaces |
| **Reserve at serve, confirm at beacon** | A pending entry with a 5-minute TTL; reads count confirmed + pending; the beacon confirms; expiry releases | No lag overshoot, no permanent over-count | Two writes per ad; pending state | **Default** |

**How consistent:**

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Strict | Conditional reserve "count + pending < cap" on the user's shard leader, on the critical path | Zero overshoot | +1–2 ms and an RPC per request; cap-store availability becomes ad availability | Contractual caps |
| **Read, then reserve asynchronously** | Counters arrive with the user-state read; reserve after responding | No added latency | Overshoot when two requests of the same user overlap in the ~100 ms window | **Default** |
| Eventual across regions | Asynchronously replicated counters | Local reads anywhere | Overshoot during replication lag and failover | Travelling users, disaster recovery |

A user's ad requests are usually seconds apart, so the chance a request overlaps the previous
one's 100 ms window is about 100 ms ÷ 10 s = 1%; a violation also needs the count
to be exactly at cap − 1 and the same ad set to win both auctions, which puts it well below the
0.1% SLO. Measure it from the confirmed-impression log rather than trusting the estimate.

**Exact or approximate? Do the arithmetic first.**

- **Exact per-user map:** ~30 capped ad sets per day × 8 B (4-byte ad-set hash, 2-byte day,
  1-byte count, 1-byte pending) = 240 B of payload per user; 1B users = 240 GB. A RAM KV adds
  ~80 B per user (key, hash-table entry, allocator), so ~320 GB per copy and 640 GB with two
  replicas; provisioned at ~50% fill (fragmentation, snapshot forks) that is ~1.3 TB = 50 nodes ×
  ~26 GB, **\~\$13k/month** at \$10/GB (section 11). The shard count is set by operations (2.1M
  writes/s ÷ ~100k ops/s per shard ≈ 21–25 shards, × 2 replicas = 50 nodes), and bytes happen
  to fit the same 50 nodes.
- **One global Count-Min sketch** over (user, ad set) pairs ([`probabilistic/cms.hpp`](../probabilistic/cms.hpp)):
  with $w = e/\varepsilon$ counters per row ($e = 2.718$ here, not the pacing error) and
  $d = \ln(1/\delta)$ rows, the error is ≤ $\varepsilon N$ except with probability $\delta$
  ([`probabilistic`](../probabilistic/) section 6). Take $\delta$ = 1% and
  $N = 5 \times 10^{10}$ impressions a day. Keeping $\varepsilon N \lt 1$
  for a cap of 3 needs $w = e/\varepsilon \ge e \times 5 \times 10^{10} \approx 1.4 \times 10^{11}$
  counters per row, $7 \times 10^{11}$ cells with $d = 5$: about 3x the exact map's bytes even at
  one byte per cell, and a day's entries cannot be expired per user.
- **A Count-Min sketch per user:** $N \approx 50$ impressions/day, so $\varepsilon \lt 1/50$,
  $w = \lceil e \times 50 \rceil = 136$, $d = \lceil \ln(1/0.01) \rceil = 5$: 680 one-byte counters
  = 680 B, **2.8x the exact map**, and 6.8 KB for a heavy user with 500 impressions.

So caps stay exact. Sketches belong where the key space is huge and the threshold is large:
Count-Min for per-IP and per-device velocity in invalid-traffic rules (thresholds in the hundreds;
its one-sided error only over-flags, and flagged keys are confirmed exactly, as in
[`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) section 6.4), and HyperLogLog
([`probabilistic/hll.hpp`](../probabilistic/hll.hpp)) for **reach**, the unique users a campaign
reached: 12 KB per sketch at 0.81% standard error (about 2 of 3 answers are within it), mergeable across
regions and days by register max,
used by reach-and-frequency buys and by the delivery forecaster. If a sketch ever does enforce a
cap-like limit, its error direction is the safe one: Count-Min never under-counts, so it
under-delivers and never over-shows.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x requests | 1,110 leaves and 1,550 GPUs | Heavy candidates 200 → 100 if auction recall holds; distill the heavy ranker; cache user-side encodings for a session |
| 10x ad sets (50M, long-tail and automated campaigns) | ~60 GB per leaf, slow snapshot builds, 10x larger eligible sets | Document-partition the index by ad-set hash into ~4 shards with scatter-gather and hedging; tighter upper-bound pruning; ANN-first retrieval for automated campaigns |
| More formats and surfaces in one auction | GSP's per-click, per-slot model does not fit video, carousel and organic-mixed slots | A VCG-style allocation over heterogeneous slots, with the value model per format |
| Multi-region | Global budgets, regional requests; users who travel | Regional serving stacks; per-region budget slices rebalanced every minute (6.4); user state and caps homed by `user_id` (a failed-over user may exceed a cap by one); index and models replicated read-only and versioned |
| Identifiers disappear | Per-user features, caps and conversion labels | Contextual and on-device signals, aggregated measurement (variant 3) |

The decision that ages worst is **sharding the index too early**: a replicated 6 GB index has no
fan-out tail and no cross-shard top-k merge. Shard only when RAM forces you, and then partition by
ad set (documents), never by term, so each shard answers independently
([`search_geo/distributed_search.hpp`](../search_geo/distributed_search.hpp) `term_partition_cost`).

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User / advertiser impact |
|---|---|---|---|
| Heavy ranker slow or down | Deadline-exceeded rate | Auction on light-ranker scores, logged `degraded`; shed exploration first | Slightly lower revenue |
| One leaf slow (GC, noisy neighbour) | Per-replica p95 | Hedged request to a second leaf after the p95 ([`reliability/resilience.hpp`](../reliability/resilience.hpp)) | None |
| User-state store slow | p99 > 10 ms | Contextual features only; ad sets with strict caps become ineligible for that request | Less relevant ads |
| Frequency-cap store down | Error rate | Strict-cap ad sets ineligible (fail closed for them); best-effort caps fail open with a per-mixer in-memory limit | Some under-delivery |
| Pacing service down | Age of the pacing table | Static stability: mixers keep the last table; after 5 minutes stale, λ decays and campaigns within 10% of budget stop | Under-delivery, never overspend |
| Spend stream lagging | Watermark lag vs wall clock | More campaigns enter lease mode (the trigger uses the measured $L$); alert | More conservative delivery |
| Index updates stuck | Age of the last applied CDC offset and kill-list message | The kill list is a separate path; if it is stale > 60 s, campaigns above 90% of budget stop serving | Paused ads may serve: page |
| Miscalibrated model release | Predicted/observed ratio per segment, revenue per 1,000 requests, price distribution | Canary gates; automatic rollback to the previous version | Mispriced auctions within the canary slice |
| Kafka unavailable for the served log | Producer errors | Local durable spool, drained later, exactly as the click tracker in [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) | Billing and pacing delayed; pacing treats it as lag |
| Bot flood | Invalid-traffic rate, per-IP velocity | Pre-bid filtering and per-IP limits; no auction, no charge | None for advertisers |

The property to say out loud: **degrade toward fewer ads and under-delivery, never toward
overspend or unbillable impressions.** An empty slot costs \$0.01 in expectation (2% CTR × \$0.50), an
empty response \$0.0125 (1.25 slots); an
unexplainable charge costs an advertiser's trust.

---

## 9. Security, privacy and abuse

- **Invalid-traffic hooks, three tiers.** *Pre-bid*, in the mixer: data-center IP ranges, the
  IAB/ABC Spiders and Bots list, malformed or replayed requests, per-IP token buckets
  ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)) and per-device Count-Min
  velocity ([`probabilistic/cms.hpp`](../probabilistic/cms.hpp)): suspected bots get no auction,
  no charge and no training label. *Post-serve*, in the aggregator: dedup, real-time rules, the
  T+1 model and refunds ([`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) section 6.4).
  *Deep scoring* of accounts, devices and publishers with a risk platform
  ([`38-fraud-detection.md`](38-fraud-detection.md)). Keep invalid traffic out of both training
  labels (bots poison pCTR) and pacing spend (bots drain budgets): real-time invalid-click
  verdicts are subtracted from the spend stream.
- **Advertiser abuse.** Malicious creatives and cloaked landing pages: creative review before
  serving and periodic re-crawls of landing URLs. Account takeover of an advertiser: step-up
  authentication on budget and payment changes ([`security`](../security/)), and a spend-velocity
  anomaly check (a dormant account suddenly spending \$50k an hour pauses for review).
- **Competitor budget draining** by click fraud is handled by invalid-click refunds and by the
  pacing subtraction above, so a drained budget is restored before the day ends.
- **Privacy.** Consent signals gate personalized targeting and what is logged; user identifiers
  are salted hashes in logs; custom audiences require a minimum size so an advertiser cannot
  target one person; in the US, ads in special categories (housing, employment, credit) have
  restricted targeting options on major platforms following civil-rights settlements. Deletion
  requests remove audience memberships and user state at once and purge logs within the
  retention policy ([`security`](../security/) section 17).
- **Tenant isolation.** An advertiser's customer list is its data: never used for another
  advertiser, and reports apply minimum-cell thresholds before export.

---

## 10. Observability, SLOs and experiments

| SLI | SLO |
|---|---|
| Ad decision latency | p99 ≤ 100 ms |
| Degraded responses (any fallback stage) | < 0.5% of requests |
| Fill rate per surface | Within 2% of the 7-day baseline |
| Calibration: predicted/observed clicks per segment | 0.95–1.05 |
| Pacing error, hourly, paced campaigns | Within 5% of target for 95% of campaigns |
| Overspend | < 1% of budget for 99% of campaigns; < 0.2% of total spend |
| Pause-to-stop latency | p99 < 10 s |
| Frequency-cap violations | < 0.1% of capped impressions |
| Spend pipeline lag | p99 < 20 s |
| Auction recall of the light ranker (sampled) | > 99% |

Dashboards: revenue per 1,000 requests by surface and country, price and reserve distributions,
calibration per segment and model version, fallback rates per stage, pacing curves for the top
campaigns, lease-mode counts, kill-list age.

**Experiments on a marketplace lie by default.** User-randomized A/B tests are fine for changes
that do not move spend. Anything that changes spend (ranking, reserves, pacing, ad load) couples
the arms through shared budgets: if treatment wins more auctions, it exhausts budgets earlier, and
in the afternoon control has fewer competing campaigns. Treatment looks like a revenue win, control
looks like a loss, and at 100% the effect is smaller or gone.

| Design | How it works | Pros | Cons |
|---|---|---|---|
| User-split | Hash users into arms ([`observability/experiments.hpp`](../observability/experiments.hpp) `assign`) | Many units, high power | Biased when budgets bind |
| **Budget-split** | Users split as usual *and* each campaign's budget is split into per-arm sub-budgets in proportion to traffic (LinkedIn, KDD 2021) | Each arm is a self-contained marketplace; unbiased for budget effects | Pacing runs per arm; small budgets get noisy |
| Advertiser-split | Randomize campaigns | Isolates advertiser-side changes (a new bidder) | Few units, high variance; advertisers still compete across arms |
| Switchback | Alternate the whole marketplace between policies in time slices | Captures equilibrium effects | Carry-over between slices; needs many slices |

Statistics from [`observability/experiments.hpp`](../observability/experiments.hpp): check sample-ratio
mismatch first (a broken assignment fakes a win); ad revenue per user is heavy-tailed, so use
CUPED with pre-period revenue. With the per-user standard deviation at 5x the mean, detecting a
0.5% change needs $n = 16\sigma^2/\delta^2 = 16 \times 25 / 0.005^2 = 1.6 \times 10^7$ users per arm
(16 is the 15.7 of [`30-experimentation-platform.md`](30-experimentation-platform.md) section 2,
rounded: 5% false alarms, 80% power):
1.6% of DAU, affordable here, impossible for a small marketplace. Ad-load and quality changes also
need **long-term holdouts** because ad blindness builds over weeks. The platform side is in
[`30-experimentation-platform.md`](30-experimentation-platform.md).

---

## 11. Cost

Prices are the canonical ones from [`README.md`](README.md) section 5.4: a 4 vCPU / 16 GiB VM at
~\$140/month, the 4 vCPU / 32 GiB memory-optimized VM of
[`principal/cost_model.hpp`](../principal/cost_model.hpp) at \$0.252/hour ≈ \$184/month, RAM at
\$10/GB-month, object storage at \$0.023/GB-month, cross-AZ transfer at \$0.02/GB. **Deviations,
stated:** there is no canonical GPU price, so GPUs are \$2.50/hour (the figure
[`29-recommendation-system.md`](29-recommendation-system.md) uses); SSD-backed KV nodes are
\$1,000/month each (an assumption).

| Item | Arithmetic | \$/month |
|---|---|---|
| Ad mixers | 926k ÷ (1,500 req/s per 4-vCPU VM, assumed × 0.6) = 1,029 VMs × \$140 | 144,000 |
| Ad leaves | 111 boxes × 32 vCPU = 888 memory-optimized 4-vCPU units × \$184 | 163,400 |
| Heavy-ranker GPUs | 155 × \$2.50 × 730 h | 282,900 |
| Embedding tables | ~1 TB (assumed) × 2 replicas × \$10/GB | 20,000 |
| User-state store | 2B users × 10 KB = 20 TB × 2 replicas = 40 TB on 24 SSD nodes × \$1,000 | 24,000 |
| Frequency-cap store | 240 GB payload + ~80 B/user overhead = 320 GB × 2 replicas ÷ 50% fill ≈ 1.3 TB = 50 nodes (25 shards × 2) × ~26 GB × \$10 | 13,000 |
| Served-log replication | 15 TB/day × 30 × 2 extra replicas = 900 TB × 1,000 × \$0.02 | 18,000 |
| Brokers, stream jobs, pacing, index builders | ~150 VMs × \$140 | 21,000 |
| Logs and training data | (3 TB/day × 90 d + 11.8 TB/day × 30 d) = 624 TB × 1,000 × \$0.023 | 14,400 |
| Training GPUs | 256 (production + experiments) × \$2.50 × 730 h | 467,200 |
| **Total** | | **≈ \$1.17M** |

That is **0.008% of the \$15B/month it bills**, or about \$0.001 per 1,000 ad requests (1.2 ×
10¹² requests a month) against \$12.50 of revenue per 1,000. The arithmetic says where the money
is:

1. **Revenue levers dwarf infrastructure.** 1% of requests timing out costs \$5M/day, 1% overspend
   gives away \$5M/day, both more than four months of the whole infrastructure bill. Buying
   headroom, hedged requests and calibration monitoring is cheap insurance.
2. **Heavy-ranker candidates.** 200 → 100 halves the \$283k GPU line if auction recall stays
   above 99%.
3. **Training experiments** are the largest line, and their count is an organizational budget,
   not a technical one.
4. **Commitments** on the steady fleet: mixers and leaves (\$307k) at the 3-year factor 0.40 cost
   \$123k, saving ~\$184k/month.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Targeting, a CTR model, "highest bid wins" | Billing models, eCPM ranking, budgets, caps, a latency budget per stage | Asks how advertisers pay and who bids (autobidding); frames overspend, timeouts and calibration as money with explicit bounds |
| Data & storage | A campaigns table queried per request | Compiled, replicated targeting index; per-user state co-partitioned; served log with prices | The served log as the contract for billing, training and disputes (scores, runner-up, versions); kill list separated from the index path |
| Scaling | Shard everything | Funnel sized from FLOPs and latency; replicate a RAM-sized index; GPU count | Auction recall and calibration as the metrics that let you cut candidates; shard the index only when RAM forces it, by document |
| Failure handling | Retries | Deadlines and fallbacks per stage, hedged leaves | Fail toward under-delivery: static stability for pacing, fail-closed for strict caps, lease mode near exhaustion |
| Cost / operability | Server count | Monthly bill, GPU line | Infra is 0.008% of billings; spends it on headroom; knows 1% of timeouts or overspend is \$5M/day |
| Evolution | Better model | Online training, new formats | Pacing equilibria and autobidding; budget-split experiments; the path to an exchange or to identifier-free targeting |

**Principal-only insights**

1. **Calibration is part of the pricing system.** Predictions set prices and pacing, so a segment
   bias moves money between advertisers. Per-segment calibration with an SLO and canary gates
   belongs next to the auction, not in a model team's notebook.
2. **Overspend is a distributed-systems bound, not a model problem.** It is $r(L + S)$ for the
   fleet; you shrink $L$ and $S$, cap $r$ relative to the remaining budget, switch the tail to
   leases, and book CPC liability at expected cost. Say the bound with numbers.
3. **With autobidding, the auction is between your own agents.** Design the bidder (value × λ),
   the pacing controller and the auction format together; a truthful auction keeps the bidder
   simple, first-price makes sense only where external bidders sit.
4. **Experiments lie when arms share budgets.** Budget-split designs and long-term holdouts are a
   platform investment that changes which launches look good; without them the org ships
   changes that only win at 1% traffic.
5. **Do not build** a general rules engine for targeting (a conjunction index is enough), a sketch
   for frequency caps (the exact map is smaller), or a central budget service on the request path.
   Build the served log right first: impression id, price, scores, runner-up and versions are
   what billing, training and every dispute will read for years.

---

## 13. Common mistakes and red flags

- Ranking by bid alone, or by pCTR alone, instead of expected value per impression.
- Querying the campaign database per request; a remote fetch per candidate.
- Treating pCTR as a ranking score only: no calibration, no downsampling correction, no
  per-segment monitoring.
- "Check the budget in Redis before each impression": a central counter on the hot path, or no
  answer to the stream lag.
- No overspend bound; ignoring that CPC spend arrives minutes after the impression.
- Frequency caps counted only at serve (under-delivery) or only at the beacon (overshoot), and
  reaching for a sketch without the $\varepsilon N$ arithmetic.
- Pauses that wait for an index rebuild.
- Prices not logged with the impression; nothing to answer a billing dispute with.
- User-split A/B tests for pacing or reserve changes.

---

## 14. Follow-up questions

1. Why not rank by bid alone?
   <details><summary>Answer</summary>

   The platform is paid per click (or per conversion), so the expected revenue of showing ad $i$
   is $b_i \times \text{pCTR}_i$, not $b_i$. A \$10 bid with a 0.1% CTR earns \$0.01 per impression;
   a \$1 bid at 5% earns \$0.05. Ranking by bid also shows ads nobody wants, which lowers
   long-term engagement; the quality term in the score exists for the same reason.

   </details>

2. An advertiser paused an ad set and it served for two more minutes. What happened and what is the fix?
   <details><summary>Answer</summary>

   The pause travelled with ordinary edits through CDC, the index delta stream, or waited for a
   snapshot rebuild; or one region's leaves lagged. Fix: pauses and budget exhaustion travel on a
   separate kill-list topic that every leaf checks first; leaves report the config version they
   serve (`serving_status`), and pause-to-stop latency is an SLO (p99 < 10 s) with an alert on
   kill-list age.

   </details>

3. New ads' pCTR is overpredicted by 15%. What are the consequences?
   <details><summary>Answer</summary>

   New ads rank too high, win auctions they should lose and, in a second-price auction, pay
   *less* per click, because the price is the next score divided by their own (inflated) pCTR:
   1 − 1/1.15 = 13% less. Revenue drops, users see worse ads, and established advertisers lose
   delivery. Fix with a per-segment calibration layer keyed on ad age, monitor
   predicted/observed per segment, and make the new-ad exploration boost explicit and logged
   instead of hiding it in a biased model.

   </details>

4. How do you set reserve prices?
   <details><summary>Answer</summary>

   Per segment (query class, surface, country), from logged bid and score distributions: the
   revenue-maximizing reserve depends on the value distribution (Myerson), and matters most in
   thin auctions where it sets the price. Validate with an experiment that controls for budget
   interference, watch advertiser churn and fill rate as guardrails, and keep reserves stable and
   explainable: advertisers see them as price.

   </details>

5. A campaign with a \$50 daily budget spent \$80. Walk through the possible causes.
   <details><summary>Answer</summary>

   (1) It spent unpaced at a high rate and the fleet kept serving for $L + S$ after exhaustion:
   the lease-mode trigger was too late for its rate. (2) It is CPC and clicks on impressions
   served before the stop kept arriving; liability was not booked at expected cost, or pCTR was
   overpredicted. (3) Two regions each spent a slice that was not rebalanced. (4) A double count or
   a dropped spend event in the spend stream. Check the provisional-spend series against billing,
   and the lease logs. Billing caps what the advertiser pays; the excess is platform cost.

   </details>

6. The spend stream falls five minutes behind. What does pacing do?
   <details><summary>Answer</summary>

   It must not assume spend stopped. The controller uses the stream's watermark: spend after the
   watermark is unknown, so it extrapolates from the last known rate, and the lease-mode trigger
   $R \lt 3 r (L + S)$ uses the measured $L$ = 300 s, which moves many more campaigns into leases.
   Delivery becomes conservative: under-delivery, never overspend. Alert on watermark lag.

   </details>

7. A product launch needs a strict cap of one impression per user per day. How?
   <details><summary>Answer</summary>

   Put a conditional reserve ("count + pending < 1") on the user's cap-shard leader on the
   critical path for that ad set only (+1–2 ms), count at serve rather than at the beacon, and
   fail closed: if the cap store is unavailable the ad set is ineligible. The price is some
   under-delivery (ads served but never viewed still consume the cap), which the advertiser
   accepts for a strict guarantee.

   </details>

8. How do you report a campaign's unique reach across regions and days?
   <details><summary>Answer</summary>

   A HyperLogLog per (campaign, region, day), built in the stream from user hashes: $p = 14$ gives
   12 KB and 0.81% standard error. Any range or set of regions is a register-wise max merge, which
   is lossless. Contractual reach numbers come from an exact batch job; sketches built from user
   hashes are themselves personal data and stay inside the privacy boundary.

   </details>

9. How does billing know the price of a click that happens three minutes after the auction?
   <details><summary>Answer</summary>

   The price is fixed at auction time and carried in the HMAC-signed impression token, and also
   written to the served log with the runner-up score and versions. The click tracker reads the
   price from the token; the aggregator dedups on the impression id, applies invalid-click rules,
   and the T+1 batch joins clicks with served rows to produce the invoice
   ([`18-ad-click-aggregator.md`](18-ad-click-aggregator.md)).

   </details>

10. A competitor's bots click your ads to exhaust your budget. What protects you?
    <details><summary>Answer</summary>

    Pre-bid filtering keeps known bots out of the auction; real-time invalid-click rules in the
    aggregator mark the clicks, and their cost is subtracted from the spend stream so pacing does
    not stop the campaign; the T+1 invalid-traffic model refunds whatever was missed. The bots'
    impressions and clicks are also excluded from training labels, so they cannot bend pCTR.

    </details>

### Variants to practice

1. **The platform becomes an ad exchange: every request is also auctioned to 20 external demand-side platforms over OpenRTB with a 100 ms timeout.**

   <details><summary>What changes</summary>

   The auction format flips to first-price, because external bidders cannot trust a second-price
   auction they cannot audit, and they shade their own bids. The new number is bandwidth: at peak
   926k requests × 20 bidders = 18.5M outbound bid requests/s × ~2 KB = 37 GB/s, which sizes the
   network; the bill follows the **average**, 463k × 20 × 2 KB = 18.5 GB/s × 2.59M s ≈ 48 PB a
   month, roughly \$2.4M/month at \$0.05/GB of egress, about twice this system's entire
   infrastructure bill. So the exchange shapes traffic: it sends each bidder only the requests it
   is likely to bid on and enforces per-bidder QPS caps with the token buckets of
   [`reliability`](../reliability/), while a deadline per bidder and a straggler policy keep the
   100 ms budget.

   </details>

2. **Advertisers buy guaranteed delivery: "10M impressions to US adults 18–34 in March at a fixed CPM", alongside the auction.**

   <details><summary>What changes</summary>

   Pacing flips from budget-constrained to delivery-constrained: under-delivery is now a contract
   breach, so guaranteed campaigns get priority in allocation and the auction gets what is left.
   The new number is forecast inventory: if the segment has ~200M eligible impressions in March,
   this contract needs 5% of it, and contracts that overlap the same users must be allocated
   jointly (Yahoo described a dual-based allocation plan, SHALE, at KDD 2012). Reach and frequency
   forecasting runs on mergeable HyperLogLog sketches per segment from
   [`probabilistic`](../probabilistic/), and the throttling form of pacing replaces the multiplier
   because the price is fixed.

   </details>

3. **Cross-app and third-party identifiers disappear (mobile tracking consent, cookie restrictions): only first-party ids and aggregated, delayed conversion reports remain.**

   <details><summary>What changes</summary>

   Per-user features, frequency caps and conversion labels all flip. Retrieval and ranking lean on
   context and on-device signals; caps exist only per first-party id, so cross-site caps become
   best effort. pCVR is trained on aggregated, delayed and possibly noised conversion reports, so
   the label join of section 5 becomes a calibration problem against aggregates rather than an
   event-level join. Sketches built from identifiers count as personal data, which is the
   privacy-by-design material of [`security`](../security/) section 17 and the sketch privacy
   caveat of [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) variant 4.

   </details>

4. **Sponsored products in a retail search engine (Amazon- or Instacart-style): ads are products, shown among organic results for a query.**

   <details><summary>What changes</summary>

   Retrieval flips from "which targeting expressions does this user satisfy" to "which products
   are relevant to this query", so the ad index becomes a text and product index with BM25 and
   WAND from [`search_geo`](../search_geo/) plus a relevance threshold an ad must pass before it
   may bid. Conversions happen on-platform within minutes, so pCVR labels are fast and exact,
   and the delayed-feedback problem of 6.2 mostly disappears. The auction now competes with
   organic results for the same slots, so the score must include the organic result it displaces
   ([`22-search-engine.md`](22-search-engine.md)).

   </details>

---

## 15. Real-world references

- **Auction theory.** Edelman, Ostrovsky and Schwarz, *Internet Advertising and the Generalized
  Second-Price Auction: Selling Billions of Dollars Worth of Keywords*, American Economic Review,
  2007; Varian, *Position Auctions*, International Journal of Industrial Organization, 2007;
  Varian and Harris, *The VCG Auction in Theory and Practice*, American Economic Review Papers and
  Proceedings, 2014 (VCG in Facebook's ad auction); Myerson, *Optimal Auction Design*,
  Mathematics of Operations Research, 1981; Ostrovsky and Schwarz, *Reserve Prices in Internet
  Advertising Auctions: A Field Experiment* (Yahoo search ads, around 2011).
- **Click prediction.** McMahan et al., *Ad Click Prediction: a View from the Trenches*, KDD 2013
  (Google: FTRL-Proximal online training, calibration, memory savings); He et al., *Practical
  Lessons from Predicting Clicks on Ads at Facebook*, ADKDD 2014 (boosted trees + logistic
  regression, data freshness, negative downsampling and its calibration correction); Naumov et
  al., *Deep Learning Recommendation Model for Personalization and Recommendation Systems* (DLRM,
  Meta), 2019; Chapelle, *Modeling Delayed Feedback in Display Advertising*, KDD 2014 (Criteo).
- **Targeting retrieval.** Whang et al., *Indexing Boolean Expressions*, VLDB 2009 (Yahoo: the
  conjunction index for matching assignments against targeting expressions).
- **Budget pacing.** Agarwal et al., *Budget Pacing for Targeted Online Advertisements at
  LinkedIn*, KDD 2014 (throttling with a controller); Xu et al., *Smart Pacing for Effective Online
  Ad Campaign Optimization*, KDD 2015; Balseiro and Gur, *Learning in Repeated Auctions with
  Budgets: Regret Minimization and Equilibrium*, Management Science, 2019 (multiplicative pacing);
  Conitzer et al., *Multiplicative Pacing Equilibria in Auction Markets* (first published at WINE
  2018).
- **Logging and joins.** Ananthanarayanan et al., *Photon: Fault-tolerant and Scalable Joining of
  Continuous Data Streams*, SIGMOD 2013 (Google: joining ad queries with clicks); Gupta et al.,
  *Mesa*, VLDB 2014 (Google's ads metrics store).
- **Experiments.** Liu et al., *Trustworthy Online Marketplace Experimentation with Budget-split
  Design*, KDD 2021 (LinkedIn).
- **Platform documentation.** Google Ad Manager's announcement of its move to a unified
  first-price auction (2019); Google Ads help pages on daily budgets (up to 2x the average daily
  budget on a day, a monthly charging limit of 30.4x) and on Ad Rank thresholds; Meta's Business
  Help Center on how its ad auction works (total value = bid × estimated action rate + ad
  quality); IAB Tech Lab, *OpenRTB* specification (variant 1).
- **Companion code:** [`search_geo`](../search_geo/) (inverted index, WAND, ANN, scatter-gather),
  [`probabilistic`](../probabilistic/) (Count-Min and HyperLogLog sizing),
  [`reliability`](../reliability/) (`simulate_distributed` for the overspend bound, hedging),
  [`stream_processing`](../stream_processing/) (spend windows and joins),
  [`observability`](../observability/) (experiment statistics); the ML repo's
  [evals module](https://github.com/aman1117/ml/tree/main/evals) (calibration, error bars).

Related designs: [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) (counting, dedup and
billing of what this system serves), [`29-recommendation-system.md`](29-recommendation-system.md)
(the same funnel without money), [`30-experimentation-platform.md`](30-experimentation-platform.md)
(the experiment platform), [`38-fraud-detection.md`](38-fraud-detection.md) (risk scoring for
invalid traffic and advertiser abuse), [`22-search-engine.md`](22-search-engine.md) (search ads
retrieval).
