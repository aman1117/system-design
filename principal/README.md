# Thinking like a principal engineer: the interview, the design doc and the decision

Every other folder in this repo teaches a mechanism. This one teaches the judgement that sits
on top: how a system-design interview is actually graded, how to spend 45 minutes, how to turn
a vague prompt into numbers, how to state a trade-off so that it sounds like a decision rather
than a hedge, and how principal engineers make, write down and defend decisions at work. It is
a text-heavy module, but the quantitative parts are still built from scratch and checked: a TCO
calculator with tiered egress and commitment break-evens, a capacity planner with growth,
seasonality, N+2 and zone-loss survival, a weighted decision matrix that finds the exact weight
at which the decision flips, an estimation drill, and a timed mock interview with a self-grading
rubric. No spreadsheet, no vendor calculator: you see every line.

> **Prerequisite:** everything before it, ideally. At minimum
> [`../estimation/`](../estimation/) (the estimation chain, queueing, availability math),
> [`../reliability/`](../reliability/) (timeouts, retries, load shedding),
> [`../observability/`](../observability/) (SLOs, burn rates) and
> [`../architecture/`](../architecture/) (services, sagas, cells, migrations).
> **Used by:** every design in [`../interviews/`](../interviews/README.md). The worked interview
> in section 8 is [`../interviews/05-news-feed.md`](../interviews/05-news-feed.md); the cost and
> capacity models are used in [`../interviews/27-instagram.md`](../interviews/27-instagram.md),
> [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md)
> and [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md); the
> decision matrix in [`../interviews/17-payment-system.md`](../interviews/17-payment-system.md).

## Files

| File | What it teaches |
|------|-----------------|
| `mock_interview.py` | A timed mock: `PROBLEMS` (the 28 designs in `../interviews/` and their hard parts), `PHASES` (budgets, phrases, traps), `PROBES`, `FOLLOW_UPS` (100 in 10 themes), and the 7-signal rubric `level_from_scores()`. `--seed`, `--minutes 60`, `--problem 17`, `--grade`, `--followups`. |
| `framework_visual.py` | Terminal walkthrough of the 45-minute framework on a news feed: clock, what you say and draw, the probe, the signal. |
| `estimation_drill.py` | `make_problem()` (seeded problems in six product shapes), `solve()` (DAU → QPS → storage → egress → servers), `grade()` (2x / 10x tolerance), `newsfeed()`. `--quiz` grades you. |
| `tradeoff_matrix.py` | `Decision`, `flip_interval()` (exact weight range where the winner survives), `brute_flip()`, `tornado()`, `win_probability()` (Monte Carlo). Example: a payments-ledger datastore. |
| `cost_model.py` | TCO with approximate 2024 us-east-1 list prices: `tiered_cost()`, `compute_cost()` (on-demand vs commitments), `monthly_bill()` for three architectures, `commitment_breakeven()`, `build_vs_buy()`. |
| `capacity.py` | `forecast()`, `fit_growth()` (least squares on log demand + 12 seasonal terms), `plan()` (headroom, N+spares, zone loss; which binds), `procurement()`, `overload_probability()`. |
| `principal_check.py` | Every calculator vs a hand computation, brute force or simulation: 27 checks, two negative controls, ~2.5 s. |
| `make_figures.py` → `images/` | Draws the 7 figures below from the code (~10 s). |
| `templates/` | `design_doc.md` (RFC skeleton), `adr.md` (one decision, door type, revisit triggers), `design_review_checklist.md` (nine areas), `interview_scorecard.md` (7 signals with evidence, time check, red flags). |

### Suggested order

1. Read sections 1–2 (what is graded, the framework). Run
   `python principal/framework_visual.py` and press Enter through the six phases (~2 min).
2. Read sections 3–4, run `python principal/estimation_drill.py` (< 1 s), then drill with
   `--seed 11 --quiz` until you are within 2x in under four minutes.
3. Read sections 5–7. Run `python principal/tradeoff_matrix.py` (~1 s) and change one score to
   see the flip points move.
4. Read section 8 (the worked interview) slowly, then section 9 (three levels of answer).
5. Read sections 10–11 with `python principal/cost_model.py` and `python principal/capacity.py`
   open (< 1 s each).
6. Run `python principal/principal_check.py`: every number in sections 4–11, checked (~2.5 s).
7. Read sections 12–16 with the four files in `templates/` open next to them.
8. Read sections 17–19, then do a real mock:
   `python principal/mock_interview.py` (45 min), fill in `templates/interview_scorecard.md`, and
   grade yourself with `--grade`.
9. Answer the interview check out loud, then do the exercises.

To redraw the pictures: `python principal/make_figures.py` (~10 s; needs matplotlib and numpy).

---

## 1. What system-design interviews actually grade

**The problem.** Candidates prepare as if for an exam with a right answer. Interviewers grade
*evidence of how you would behave as the senior technical person in a room where nobody knows
the answer yet*. A perfect architecture recited from memory gives no evidence; a reasonable one
reached by visible, quantified reasoning gives forty minutes of it. The signals are similar
across companies (the rubric in `mock_interview.py` is a synthesis, not any one company's form):

| Signal | What the interviewer writes down when it is strong | What sinks it |
|---|---|---|
| **Scope & requirements** | "Asked who the users are and what the top three features are; cut DMs and ads explicitly; wrote numbers next to each NFR." | Designing before agreeing what to build; or 15 minutes of questions. |
| **Handling ambiguity** | "When I said 'it's up to you', made a reasonable assumption, said it out loud and moved on." | Freezing, or asking the interviewer to decide. |
| **Trade-offs** | "For each choice named the alternative, what it costs and when they'd switch." | Technology by brand ("use Kafka") with no property attached. |
| **Technical depth** | "Went two levels down on the fan-out path: queue partitioning, idempotent inserts, celebrity threshold with numbers." | Breadth only: twenty boxes, none explained. |
| **Communication** | "Structured, checked in at phase boundaries, drew and talked in sync." | Monologue; or silence while drawing. |
| **Drive / ownership of the clock** | "Ran the interview; I only had to steer once." | Waiting to be told what to do next. |
| **Operability & cost** | "Brought up failure modes, SLOs and the monthly bill unprompted." | First mention of failure at minute 44. |

**How the bar moves with level.** The same seven signals, scored 1–4, with a different bar:

![The bar per level on 7 signals](images/level_radar.png)

**What to look at:** the senior polygon (blue) needs a 3 on scope, depth and communication but
only a 2 on ambiguity, trade-offs, drive and operability: a senior candidate may be steered.
The staff bar (green) is a uniform 3: *nothing* needs rescue. The principal bar (red) is a 4 on
everything except depth, where it stays at 3: principal candidates are not expected to know
more facts than staff candidates; they are expected to **reframe** the problem (a 4 means
"changed the framing", for example "the real constraint here is egress cost, not QPS").
`level_from_scores()` grants a level when no signal is more than one point below its bar and
the total meets the bar's total, so depth cannot be fully bought back with polish:
`--grade 4,4,4,2,4,4,4` reads as staff. `principal_check.py` proves the mapping monotone over
all $4^7 = 16{,}384$ score vectors.

The three sentences that summarize the levels:

- **Senior:** *designs a correct system for the stated problem.*
- **Staff:** *designs the right system for the actual problem, with trade-offs and failure
  modes, without being steered.*
- **Principal:** *also changes the problem: finds the constraint nobody stated (cost, org,
  migration, a one-way door), sizes the decision to its reversibility, and says how the design
  ages over three years.*

## 2. The 45- and 60-minute framework

**The problem.** Most failed design interviews are not wrong; they are *unfinished*. The
candidate spends 20 minutes on requirements and API, draws boxes until minute 38, and never
reaches the deep dive, which is where depth, trade-offs and operability are scored. The fix is
a clock with explicit budgets and exit conditions, which `mock_interview.PHASES` encodes:

![Time allocation in a 45- and a 60-minute interview](images/time_allocation.png)

**What to look at:** in a 45-minute interview, 15 minutes (one third) go to deep dives and the
first 15 minutes cover *all* of scoping, estimation, API and data model. That front section is
deliberately short: it exists to make the deep dive *possible*, not to score points on its own.
The 60-minute version adds time mostly to deep dives (20) and wrap-up (8).

```mermaid
flowchart LR
    A["Clarify & scope<br/>exit: 3-4 features agreed,<br/>scale and NFRs written"] --> B["Estimate & SLOs<br/>exit: the numbers made<br/>a decision"]
    B --> C["API & data model<br/>exit: access patterns<br/>pick the keys"]
    C --> D["High-level design<br/>exit: one write and one read<br/>walked end to end"]
    D --> E["Deep dives<br/>exit: 2-3 hard parts,<br/>options, numbers, choice"]
    E --> F["Wrap-up<br/>failures, SLOs, cost,<br/>10x, next steps"]
```

Phrases that move the interview forward (say them; they are signals in themselves):

| Phase | Phrase | Why it works |
|---|---|---|
| Clarify | "Let me pin down who uses this, the top three features, and the numbers that drive the design." | Announces structure; caps the questions at a handful. |
| Clarify | "I'm putting ads and DMs out of scope so we can go deep on the feed. OK?" | Scope cut + check-in: shows judgement, invites correction. |
| Estimate | "Peak reads are ~70k/s, writes ~3.5k/s, so it's read-heavy 20:1; that says precompute and cache." | Ends every number with a decision. |
| Transition | "The core flow works. The hard parts are A and B; I'd like to go deep on A first because it drives cost. Sound good?" | You choose the deep dive (drive) and justify it (judgement). |
| Hint received | "Good point; that breaks my assumption about X. Let me adjust: ..." | Coachability is a signal; arguing with a hint is a red flag. |
| Wrap-up | "If I had another week: the top risk is ..., the first alert I'd write is ..., at 10x the first thing to break is ..." | Operability, risk and evolution in one sentence. |

**When not to follow it literally.** If the interviewer opens with a deep question or wants a
conversation about a system you built, follow them: *noticing that they want something else* is
itself the ambiguity signal. Some loops weight API or data modelling more; ask the recruiter.

## 3. Requirements engineering: from a vague prompt to numbers

**The problem.** "Design Instagram" is not a requirement; it is a topic. Requirements turn it
into a problem small enough to solve in 40 minutes and specific enough that a design can be
right or wrong.

The four kinds of requirement, and the questions that extract each:

| Kind | Questions | Example answer that drives design |
|---|---|---|
| **Functional** | Who are the users? What are the top 3 actions? What is explicitly out? | "Upload photo, follow, view feed. Out: stories, DMs, search." |
| **Non-functional** | Scale (DAU, actions/user/day, sizes)? Latency SLO (p50/p99)? Availability? Durability? Consistency per read path? | "10M DAU, feed p99 < 300 ms, 99.9%, photos never lost, feed may lag 10 s." |
| **Constraints** | Existing systems? Team size? Deadline? Budget? Compliance (PII, residency)? | "EU users' data stays in the EU" (forces region-pinned storage). |
| **Failure** | What is the worst day? What must keep working when things break? | "During an outage, viewing must work even if uploads don't" (forces degradation modes). |

The last row is the one most candidates skip: asking **"what would make this fail?"** in
minute three says you design for the bad day. Every NFR carries a number and a consequence:

- *Latency:* "feed p99 < 300 ms" → the feed cannot do a fan-out read across 200 followees at
  request time (see the tail-at-scale math in [`../estimation/`](../estimation/)).
- *Availability:* "99.9%" = 8.8 hours of downtime a year; "99.99%" = 53 minutes.
- *Durability:* "never lose a photo" → replicated or erasure-coded storage
  ([`../blob_storage/`](../blob_storage/)); a different number from availability.
- *Consistency:* say it **per read path**: "a user sees their own post immediately
  (read-your-writes); followers may see it within 10 s (eventual, bounded)". One global
  consistency word for the whole system is a junior tell (see [`../replication/`](../replication/)).

**Ask without stalling:** five or six grouped questions with proposed defaults ("I'll assume
100M DAU, read-heavy, p99 under 200 ms; shout if that's wrong"). **Non-goals are requirements
too:** "out of scope: ads, ranking ML" protects the deep dive, and at work it is where scope
fights happen *before* the code exists.

## 4. The estimation drill

**The problem.** Candidates either skip estimation (and cannot justify a cache or a shard
count) or spend eight minutes on numbers they never use. Estimates exist to make **decisions**:
one machine or many, read- or write-heavy, compute or egress, how many shards.

The chain, one multiplication per step (`estimation_drill.solve()`):

```math
\begin{aligned}
\text{avg QPS} &= \frac{\text{DAU} \times \text{actions per user per day}}{86{,}400} \\
\text{peak QPS} &= \text{avg QPS} \times \text{peak factor} \quad (2\text{-}5\text{ typical for consumer traffic}) \\
\text{storage per year} &= \text{writes per day} \times \text{bytes per write} \times 365 \times \text{replication} \\
\text{egress} &= \text{read QPS} \times \text{bytes per read} \times 8 \ \text{bit/s} \\
\text{servers} &= \left\lceil \frac{\text{peak QPS}}{\text{QPS per server} \times \text{target utilization}} \right\rceil
\end{aligned}
```

The news feed of section 8, as printed by `python principal/estimation_drill.py`:

```
News feed numbers used in the worked interview (200M DAU):
  posts 1,157/s avg, 3,472/s peak; feed loads 23,148/s avg, 69,444/s peak
  fan-out on write 231,481 timeline inserts/s avg, 694,444/s peak
  timeline cache 1,280 GB raw, ~2,560 GB with overhead; posts 110 TB/yr with 3 replicas
```

Every line is a decision: read:write is 20:1 (precompute and cache reads); fan-out on write
costs ~700k inserts/s at peak (affordable for an in-memory store, but a single 50M-follower
account would cost 72 s of that whole budget, hence the celebrity special case); timelines
are ~2.6 TB of RAM (dozens of cache nodes, not thousands); post bodies are ~110 TB/year
(sharded storage, not one box).

**Safe rounding:** $1 \text{ day} \approx 10^5$ s is 16% off and changes no decision; a
million a day is ~12/s. **The grader** accepts 2x as "on target" and 10x as "right order of
magnitude", which is how interviewers listen; a 100x error (bits vs bytes, forgetting 86,400)
changes the design. Latency numbers and queueing live in [`../estimation/`](../estimation/).
A drill problem:

```
  chat: 30,000,000 DAU, 42 writes and 30 reads per user per day, 200 B per write, 200 B per read, peak x2.5
    writes       14,583/s   reads       10,417/s   read:write 0.71:1
    peak         62,500/s   storage 275.9 TB/yr (x3 replicas)   egress 0.02 Gbit/s
    cache (20% of a day's reads) 36 GB   servers at 60% 21
```

Chat is the rare *write-heavy* product (0.71:1), egress is negligible and storage (~276 TB a
year with replication) is the line that grows: a different design from the feed, learned in four
multiplications. **When not to estimate:** if the interviewer says "assume it fits", give one
sentence of scale and move on.

## 5. Deciding under uncertainty: doors, reversibility and the trade-off sentence

**The problem.** The two classic failures are opposite: weeks of debate over a reversible
choice (a cache TTL), and a rushed irreversible one (the partition key of a ten-billion-row
table). The principal skill is to **size the process to the reversibility**. Amazon's
vocabulary (Bezos, 2015 shareholder letter): **Type 1** decisions are *one-way doors* that
deserve slow deliberation; **Type 2** are *two-way doors* that small groups should make quickly;
large organizations drift into using the heavy process for both. In system design:

| One-way doors (slow down, write an ADR) | Two-way doors (decide in the meeting) |
|---|---|
| Partition/shard key of a large table; ID format exposed to clients | Cache TTLs, pool sizes, timeouts, instance types |
| Public API contracts and webhook payloads (clients you don't control) | Internal RPC shapes behind a version you own |
| The consistency guarantee you promise users ("your write is visible") | Load-balancing algorithm, retry policy |
| Data residency, key hierarchy; event schemas with many consumers | A feature behind a flag; batch sizes |

Two refinements make this principal-level: **doors can be re-engineered** (a repository
interface, a versioned API or a dual-write turns a one-way door into a two-way door, at a price
you can name), and **the cost of reversing grows with time** (a partition key is an afternoon at
10 GB and a quarter-long migration at 100 TB; see [`../architecture/`](../architecture/)).

**The trade-off sentence.** Every decision you state should fit this template:

> **"X gives us A at the cost of B; we accept that because C; we would revisit if D."**

A is the benefit, B the price, C why this context accepts it, D an *observable* trigger:

- "Fan-out on write gives us ~5 ms feed reads at the cost of ~200x write amplification; we accept
  that because reads outnumber writes 20:1; we'd revisit if average follower count passed ~1,000
  or if most stored timelines were never read."
- "A single Postgres primary gives us multi-row transactions and an engine the team knows, at
  the cost of a write ceiling around one big machine; we accept because we need ~2k writes/s and
  a large instance handles an order of magnitude more; we'd revisit at sustained 10k writes/s or
  when a second region must accept writes."
- "Failing open on the rate limiter keeps the API up when Redis is down, at the cost of no abuse
  protection during that window; we accept because a limiter outage is minutes and abuse needs
  hours to matter; we'd revisit for the login endpoint, which fails closed."
- "Rejecting requests at 429 under overload drops some users fast, at the cost of visible errors;
  we accept because the alternative is a queue that times out everybody (see
  [`../reliability/`](../reliability/)); we'd revisit with priority classes if paid traffic grows."

The D clause turns an opinion into a **falsifiable** decision; it is the "revisit when" of
`templates/adr.md`. **When not to deliberate:** for a close two-way door, pick in under a minute
and say so ("close and reversible, so A"); visible agonizing over small things is a negative
signal at staff+.

## 6. Decision matrices and sensitivity: what would have to be true?

**The problem.** Teams argue about *conclusions* ("DynamoDB!") when they disagree about
*weights* (five-year scale vs team familiarity). A weighted matrix makes weights explicit, and
its value is the **sensitivity analysis**: which belief would have to change for the answer to
change. `tradeoff_matrix.ledger_decision()` scores datastores for a new payments ledger (~2k
writes/s); the scores are illustrative judgements:

```
  criterion                        weight  Postgres + r  DynamoDB-sty  Spanner-styl
  Correctness (multi-row ACID)        5.0             5             3             5
  Team familiarity / operability      4.0             5             3             2
  5-year scale headroom               3.0             2             5             5
  Cost at current scale               3.0             5             3             2
  Reversibility / lock-in             2.0             4             2             3
  Multi-region readiness              2.0             2             4             5
  weighted score                                   4.11          3.32          3.68

  Flip points (one weight at a time, others fixed):
    Correctness (multi-row ACID)     now 5: never flips
    Team familiarity / operability   now 4: below 1.33 -> Spanner-style NewSQL
    5-year scale headroom            now 3: above 5.67 -> Spanner-style NewSQL
    Cost at current scale            now 3: below 0.33 -> Spanner-style NewSQL
    Reversibility / lock-in          now 2: never flips
    Multi-region readiness           now 2: above 4.67 -> Spanner-style NewSQL
```

**The flip point, derived.** Vary one weight $w_k$ with the others fixed. For the winner $\ast$
and a challenger $j$, let $A$ be the weighted sum over the other criteria and $W$ their total
weight. The gap in weighted-average score is

```math
\text{gap}(w_k) = \frac{(A_\ast - A_j) + w_k\,(s_{k\ast} - s_{kj})}{W + w_k}
```

The denominator is positive, so the sign of the gap is the sign of a **linear** function of
$w_k$: there is exactly one crossing, at $w_k = (A_\ast - A_j)/(s_{kj} - s_{k\ast})$. For
scale headroom: Postgres's other criteria sum to $25 + 20 + 15 + 8 + 4 = 72$, NewSQL's to
$25 + 8 + 6 + 6 + 10 = 55$, and NewSQL scores 3 points higher on scale, so the flip is at
$17/3 = 5.67$. `principal_check.py` confirms the closed form against a brute-force weight scan
on 241 criteria of 61 random decisions with 0 mismatches.

![Tornado chart and win probability for the ledger decision](images/decision_tornado.png)

**What to look at:** left, the tornado: each criterion's weight swung by −50% (blue) and +50%
(red), plotted as Postgres's lead over the runner-up. Every bar stays positive, so no single
±50% change flips the decision; the longest bars (team familiarity, scale headroom) are where
the argument really is. The annotations give the exact flip points: the decision flips only if
scale headroom is weighted above 5.67 (vs 3 today) or team familiarity below 1.33 (vs 4).
Right, `win_probability()`: perturbing every weight by a log-normal factor (~±35%), Postgres
wins 90% of 20,000 trials; adding noise of 0.75 points to every score, 75%. The 21% for NewSQL
is the honest residual risk, which is what a principal reports.

**In a meeting:** agree weights *before* scoring (or people tune them to their favourite);
score independently and discuss the biggest disagreements; report flip points as sentences
(*"Postgres wins unless five-year scale matters nearly twice as much as cost"*), which turns the
meeting into two testable beliefs (growth forecast, hiring plan); record the flip point as the
ADR's "revisit when". **When not to use it:** two-way doors; hard constraints (compliance is a
filter, not a weight); correlated criteria (scale and multi-region both reward NewSQL, so
weighting both double-counts). The total is never objective.

## 7. Depth on demand: choosing the deep dive

**The problem.** If you deep-dive the load balancer, the interviewer will steer you to the hard
part, and you lose the drive signal. Choose yourself: (1) **where the numbers are extreme** (700k
inserts/s, a 50M-follower account, 6 PB/month of egress); (2) **where correctness can be lost**
("never", "exactly", "at most" in the requirements); (3) **where the interviewer hinted**. A
sample of `mock_interview.PROBLEMS` (all 28 are in the code, printed at the deep-dive phase):

| Problem | Deep dives worth doing |
|---|---|
| [URL shortener](../interviews/01-url-shortener.md) | ID generation without coordination; hot keys and cache sizing; custom aliases |
| [Rate limiter](../interviews/02-rate-limiter.md) | algorithm and burst semantics; global vs local counters; fail open or closed |
| [News feed](../interviews/05-news-feed.md) | fan-out on write vs read and celebrities; timeline cache sizing; ranking latency |
| [Chat](../interviews/06-chat-system.md) | connection servers and presence; per-conversation ordering; offline delivery |
| [Notifications](../interviews/07-notification-system.md) | dedup keys vs exactly-once; provider rate limits and retries; preferences |
| [Video streaming](../interviews/10-video-streaming.md) | transcoding pipeline; CDN economics; adaptive bitrate |
| [Payments](../interviews/17-payment-system.md) | idempotency end to end; double-entry ledger; reconciliation |
| [Ad clicks](../interviews/18-ad-click-aggregator.md) | exactly-once counting; late events and watermarks; fraud and dedup |
| [LLM serving](../interviews/24-llm-serving-platform.md) | GPU scheduling and batching; KV-cache memory; multi-tenant fairness and cost |

**How deep is deep?** Three levels on the same topic, fan-out in a news feed:

| Level | What you say |
|---|---|
| 1 (names) | "Use a message queue and workers to fan out." |
| 2 (mechanism) | "Partition the fan-out queue by author; workers insert `post_id` into each follower's bounded list; inserts are idempotent keyed by `(follower, post_id)`, so redelivery is harmless." |
| 3 (numbers, failure, policy) | "~700k inserts/s at peak; lag is the SLI with a 5 s SLO; under backlog we fan out to recently active followers first and let inactive ones be rebuilt on read; accounts above ~10k followers skip fan-out and are merged at read time, which caps any single post at 10k inserts." |

Staff reaches level 3 on one topic; principal reaches it on two and connects them ("the same
backlog policy protects us in the viral-event failure"). **When not to go deep:** when the
interviewer wants breadth, or the core flow is not yet correct.

## 8. A worked 45-minute interview: design a news feed

This is a transcript-style walkthrough of a strong (staff-to-principal) performance, with the
interviewer's likely probes. The numbers come from `estimation_drill.newsfeed()`; the full
reference design is [`../interviews/05-news-feed.md`](../interviews/05-news-feed.md). Run
`python principal/framework_visual.py` for the compressed version.

**[0:00] Interviewer:** Design a news feed, like Twitter's home timeline.

**[0:15] You:** Let me pin down scope and the numbers that drive the design. Users follow other
users; the home feed shows posts from people they follow, newest or lightly ranked. I'd like to
cover posting, following, and loading the feed with pagination. I'll put ads, DMs, search and
the ranking model out of scope, and treat media as a URL to object storage. OK?

**[0:45] Interviewer:** Fine. Ranking is simple, recency plus a few signals.

**[1:00] You:** Scale: I'll assume 200M daily active users, each loads the feed about 10 times a
day and posts about every other day; average 200 followees, but a long tail with accounts
followed by tens of millions. Latency: feed load p99 under 200 ms. Freshness: a post shows up
in followers' feeds within about 5 seconds. Availability 99.9% for reads; I care more that the
feed loads than that it is perfectly fresh. A user must see their own post immediately.

**[2:30] Interviewer:** Why does seeing your own post matter?

**[2:40] You:** Because it is the one inconsistency users notice: post something, refresh, it is
not there, post again: duplicates. So read-your-writes for the author, eventual (bounded at
~5 s) for everyone else. That lets me use asynchronous fan-out without a user-visible bug.

*Signal: consistency stated per read path, with the user-visible reason.*

**[3:30] You:** What would make this fail? A celebrity posting (write amplification), a viral
event (traffic spike on both paths), and the fan-out pipeline falling behind. I'll keep those
three in mind.

**[5:00] You (estimation):** Posts: 200M × 0.5 = 100M/day, ~1,157/s average, ~3.5k/s at a 3x
peak. Feed loads: 200M × 10 = 2B/day, ~23k/s average, ~70k/s peak. So read:write is 20:1; that
says precompute. Fan-out on write: 1,157 posts/s × 200 followers ≈ 231k timeline inserts/s
average, ~700k/s peak. Timelines: 800 post IDs × 8 bytes × 200M users = 1.28 TB, call it 2.6
TB in a cache with overhead: dozens of cache nodes. Post bodies at ~1 KB: 100 GB/day, ~110
TB/year with 3 replicas.

**[8:30] Interviewer:** 700k writes a second sounds like a lot.

**[8:45] You:** For a disk-backed database it is; for an in-memory list store sharded over
dozens of nodes it is roughly 10–20k small operations per node per second, which is
comfortable. The real problem is not the average; it is one account with 50M followers: one
post is 50M inserts, about 72 seconds of the *entire fleet's* peak fan-out budget. That is my
first deep dive.

*Signal: the estimate produced the deep dive. Nobody had to ask.*

**[9:00] You (API):**

```
POST /v1/posts        {text, media_ids[], idempotency_key}   -> {post_id, created_at}
GET  /v1/feed?cursor=<opaque>&limit=50                        -> {posts[], next_cursor}
POST /v1/follows      {followee_id}                           -> 204
```

Cursor pagination, not offsets, because the feed changes under the reader. The client generates
the idempotency key so a retried POST cannot create two posts.

**[11:00] You (data):** `posts(post_id PK, author_id, created_at, body, media)`, with time-ordered
IDs so that sorting by ID is sorting by time ([`../partitioning/`](../partitioning/), Snowflake
IDs), sharded by `post_id`. `follows` stored twice: by follower (whom do I follow) and by
followee (who follows me, used by fan-out), each sharded by its first column. Timelines: a
bounded list of ~800 post IDs per user in an in-memory store, sharded by user ID.

**[13:30] Interviewer:** Why store follows twice?

**[13:40] You:** Two access patterns, two keys: fan-out needs "all followers of X", the follow
button needs "does A follow B". One table makes the other a scatter-gather over every shard; a
brief mismatch between the copies is a cheap price.

**[15:00] You (high-level design):** Let me draw it and walk a write and a read.

```mermaid
flowchart LR
    C["Client"] --> GW["API gateway<br/>auth, rate limit"]
    GW --> PS["Post service"]
    GW --> FS["Feed service"]
    PS --> PDB[("Posts DB<br/>sharded by post_id")]
    PS --> OB["Outbox / CDC"]
    OB --> Q["Fan-out queue<br/>partitioned by author"]
    Q --> FW["Fan-out workers"]
    FW --> FG[("Follower graph<br/>by followee")]
    FW --> TL[("Timeline cache<br/>user_id to post ids")]
    FS --> TL
    FS --> PC[("Post cache")]
    PC --> PDB
    FS --> CEL["Celebrity posts<br/>merged at read time"]
```

**[17:00] You:** Write: the post service writes the post row and an outbox record in one local
transaction; CDC publishes it to the fan-out queue (no dual-write race, see
[`../messaging/`](../messaging/)). Workers page through the author's followers and push the
post ID into each follower's timeline list, trimming to 800. Read: the feed service reads the
user's ID list, merges in recent posts from any celebrities they follow, hydrates the top 50
from the post cache, applies the light ranking, returns a cursor.

```mermaid
sequenceDiagram
    participant U as Author
    participant P as Post service
    participant D as Posts DB
    participant Q as Fan-out queue
    participant W as Worker
    participant T as Timeline cache
    U->>P: POST /posts with idempotency key
    P->>D: insert post + outbox row in one transaction
    P-->>U: 201 post_id, also written to author's own timeline
    D->>Q: CDC publishes PostCreated
    Q->>W: deliver, at least once
    W->>T: for each follower page, add post_id if absent, trim to 800
    W->>Q: commit offset after the page succeeds
```

**[22:00] Interviewer:** Where's the single point of failure?

**[22:15] You:** No single box, but the fan-out queue is the single point of *staleness*: if it
backs up, feeds go stale (reads still work). Fan-out lag p99 is the SLI I'd alert on.

**[25:00] You (deep dive 1, celebrities):** Options: (A) push for everyone, (B) pull for
everyone (merge followees' recent posts at read time), (C) hybrid. A costs up to 50M inserts per
celebrity post and makes their followers' feeds lag behind everyone else's. B makes every read
a 200-way scatter-gather at 70k reads/s, so 14M sub-reads/s and a p99 dominated by the slowest
shard. Hybrid: push for accounts under a threshold, pull for accounts above it. Hybrid gives us
cheap reads for the 99%+ case at the cost of a merge step and two code paths; I accept that
because the merge is over a handful of celebrity accounts per user; I'd revisit if the
threshold had to drop so low that most users follow many pull accounts.

**[29:00] Interviewer:** How do you pick the threshold?

**[29:10] You:** From the budget, not by taste. If one post may consume at most ~1% of a second
of peak fan-out capacity, that is ~7k inserts, so a threshold on the order of 10k followers.
Then I'd check the read side: how many pull accounts does a typical user follow? If it's under
~10, the merge costs ~10 small cache reads, fine. Both numbers are measurable, so the threshold
is a config value tuned from dashboards, a two-way door.

*Signal: a policy derived from a budget, and explicitly reversible.*

**[32:00] You (deep dive 2, hot reads):** A celebrity's post is a hot key on one cache shard.
Replicate hot objects (a few-second in-process cache in the feed service, or N suffixed copies of
the key), with request coalescing against stampedes ([`../caching/`](../caching/)).

**[35:00] You (deep dive 3, failure):** Viral event: posts spike 5x. The queue absorbs the burst;
workers autoscale on lag; and if lag still grows we shed work in priority order: fan-out to
users active in the last day first, inactive users last (their feed is rebuilt on next login by
pulling). The user-visible effect is staleness for inactive users, nobody gets errors. Writes
never depend on fan-out succeeding, so posting stays available.

**[38:00] Interviewer:** What about people who haven't logged in for months?

**[38:10] You:** Don't maintain their timelines at all. If, say, a third of registered users are
inactive, skipping them cuts fan-out writes and cache memory proportionally; on their return we
build the timeline by pulling once (~200 reads) and mark them active. That is probably the
single largest cost lever in the design.

*Signal: cost raised unprompted, with the mechanism.*

**[40:00] You (wrap-up):** SLOs: feed p99 < 200 ms at 99.9%; posts visible to followers within
5 s for 99% of posts; alerts on burn rate of both (see [`../observability/`](../observability/)).
Top risks: fan-out lag during viral events, and hot keys. Cost: the cache fleet and the workers
dominate; the inactive-user policy is the main lever. At 10x I would split ranking into its own
service with a candidate-generation step, and shard the follower graph more finely. If I had
another week, I'd load-test the celebrity merge path, because it is the only read path that
fans out.

**[44:00] Interviewer:** Thanks, that's time.

Why it is strong: scope cut in minute one, consistency per path, every estimate used, the hard
part chosen from the numbers, three level-3 deep dives, cost and failure unprompted, the clock
never rescued. Why it reads as *principal*: the celebrity threshold derived from a budget and
made a two-way door, and inactive users identified as the dominant cost lever.

## 9. Same question, three levels of answer

None of the senior answers is wrong; each is *incomplete* in the way that caps the level.

**"How would you make this service highly available?"**
- *Senior:* "Several instances across three zones behind a load balancer, a replicated database
  with failover, health checks."
- *Staff:* "99.95% is ~4.4 hours a year. Three serial dependencies at 99.9% compose to ~99.7%,
  so we need fallbacks or the SLO is impossible. Timeouts, retry budgets, shedding; survive a
  zone loss at 85%."
- *Principal:* "Which users need 99.95%: checkout or the whole site? Degrading browse to a cached
  catalog is cheaper than a nine everywhere. The likely outage is a bad deploy, not a dead zone,
  so I'd invest first in cell-based deploys and automatic rollback (the S3 and Knight Capital
  cases in section 17)."

**"Should we use microservices?"**
- *Senior:* "Yes, so teams can deploy independently and scale parts separately."
- *Staff:* "Each hop adds latency and a failure mode, and data ownership gets hard. Split along
  bounded contexts where teams block each other; keep the rest a modular monolith."
- *Principal:* "An org question first. With 12 engineers a modular monolith gives most of the
  benefit; splitting pays off when deploy contention is the measured bottleneck. I'd enforce
  module boundaries now so the split is a two-way door later"
  ([`../architecture/`](../architecture/)).

**"The database is at 80% CPU. What do you do?"**
- *Senior:* "Add read replicas and a cache; then shard."
- *Staff:* "First find what uses it: top queries by total time. Often one missing index or an
  N+1 fixes it in days, before sharding takes quarters. Then replicas, a cache, a shard plan."
- *Principal:* "If the forecast (section 11) puts the ceiling ~14 months out and sharding takes
  ~6, the decision date is ~8 months away; cheap fixes buy time, and the shard-aware application
  changes start now because they are the long pole."

**"How much will this cost?"**
- *Senior:* "Mostly servers; we can use autoscaling."
- *Staff:* "~\$220k/month, and 73% of it is CDN egress, not servers (section 10)."
- *Principal:* "...so the levers are bytes, CDN commits and hit ratio, in that order, and cost
  per active user goes on the dashboard, because that's what the business plans with."

Senior answers the question; staff answers it **with numbers and failure modes**; principal
answers **the question behind it** (which users, which constraint, when, at what cost, owned by
whom).

## 10. Cost modelling and TCO

**The problem.** Designs spend 30 minutes on servers and never notice the bill is egress. Cost
is four multiplications (`cost_model.monthly_bill()`): instance-hours, GB-months, GB transferred
at a *tiered* rate, and requests. `cost_model.PRICES` holds **approximate 2024 us-east-1 list
prices, for illustration only**; real bills depend on region, discounts and the year, so
re-check current pricing before quoting a number at work. The proportions are what transfer.

```
architecture    commitment      compute    storage   requests     egress   cross_az      total  top line
URL shortener   on_demand        $2,786       $480         $0       $450       $133     $3,849  compute 72%
URL shortener   reserved_3y      $1,114       $480         $0       $450       $133     $2,178  compute 51%
Photo sharing   on_demand        $7,446    $12,250    $39,600   $159,290     $1,000   $219,586  egress 73%
Photo sharing   reserved_3y      $2,978    $12,250    $39,600   $159,290     $1,000   $215,118  egress 74%
Event pipeline  on_demand        $4,415    $29,030         $0         $0    $41,472    $74,917  cross_az 55%
Event pipeline  reserved_3y      $1,766    $29,030         $0         $0    $41,472    $72,268  cross_az 57%
```

![Monthly bill by category for three architectures](images/cost_breakdown.png)

**What to look at:** three different dominant lines. The URL shortener is compute-bound (72%),
so a 3-year commitment cuts its bill by 43% (\$3.8k → \$2.2k). The photo service is 73% CDN
egress (10M users × 100 views/day × 30 days × 200 KB = 6 PB/month); committing on compute saves 2%, while
shrinking images by 30% would save ~\$40k. The event pipeline is 55% **cross-AZ transfer**:
200 MB/s replicated to two other zones and read by two consumer groups crosses zone boundaries
$2/3 + 2 + 2 \times 2/3 = 4$ times per byte, ~2 PB a month at \$0.02/GB. Rack-aware consumers that
fetch from a same-zone replica (Kafka's KIP-392) remove the consumer share.

**Tiered pricing.** Egress is charged like a tax bracket. For 1 PB/month to the internet:

```math
10{,}000 \times 0.09 + 40{,}000 \times 0.085 + 100{,}000 \times 0.07 + 850{,}000 \times 0.05 = \$53{,}800
```

A flat first-tier price would say \$90,000 (+67%); `principal_check.py` uses that as a negative
control against a GB-by-GB brute force.

**Commitments.** A reservation is billed for every hour; on-demand only for the hours used. With
an effective rate of a fraction $f$ of on-demand, the break-even utilization is $u = f$: 62% for
the 1-year and 40% for the 3-year factor used here. Commit for the baseline you will surely run
for the term; keep the peak on-demand (or spot, for interruptible work).

![Commitment break-even and build vs buy](images/cost_decisions.png)

**What to look at:** left, the on-demand line crosses the 3-year line at 40% and the 1-year
line at 62% of the month: a server needed only during business hours (~35%) should stay
on-demand. Right, build vs buy for a component a vendor sells for \$45k/month: building takes 3
engineer-years (a team of 3 for a year, \$750k by month 12), then 1.5 engineers plus \$8k/month
of infrastructure, i.e. \$39k/month. Building only pays back at **month 49**, and only if the
1.5-FTE estimate holds. The real decision variables are the run cost (people, not servers) and
whether the component is differentiating.

**Build-vs-buy TCO:** people to build *and run* (on-call, upgrades, patches: the forgotten
line), infra, opportunity cost, vendor risk, exit cost, and whether it differentiates. Build what
differentiates. **When not to model in detail:** in an interview, spend one minute on the
dominant line and its lever.

## 11. Capacity planning and forecasting

**The problem.** Capacity is bought before demand arrives, sized for the peak, and padded for
failures; each padding term is a cost you should name. The sizing rule (`capacity.plan()`):

```math
\text{servers} = \left\lceil \frac{\text{peak}}{\text{per-server capacity} \times \text{target utilization}} \right\rceil + \text{spares}
```

then rounded up to an even number per zone, with one more constraint if you promise to survive
a zone loss: the remaining $z - 1$ zones must carry the peak at an *emergency* utilization
(85% here). Per-server capacity is the throughput at the latency SLO's knee from a load test
(not the throughput at 100% CPU; see the hockey stick in [`../estimation/`](../estimation/)).

```
4. The headroom tax at 50,000 QPS peak (1,000 QPS per server):
   no headroom, N+0, 1 zone                 50 servers (headroom + spares)
   60% target, N+0, 1 zone                  84 servers (headroom + spares)
   60% target, N+2, 1 zone                  86 servers (headroom + spares)
   60% target, N+2, 3 zones + zone loss     90 servers (zone loss)
   60% target, N+2, 2 zones + zone loss    118 servers (zone loss)
```

![The headroom tax and N+k at scale](images/headroom_tax.png)

**What to look at:** left, the 60% utilization target is the expensive term (50 → 84 servers);
N+2 adds 2; surviving a zone loss with 3 zones adds 4 more and becomes *the binding constraint*
above ~57% target utilization (the red line goes flat at 90), so raising the target further buys
nothing. With only 2 zones, surviving one costs 118 servers: each zone must carry the whole peak.
That is the quantitative reason to deploy in three zones rather than two. Right, a fixed N+2
does not scale: with each server down 1% of hours, a 60-server fleet spends 2.2% of hours (~196
hours a year) with more than 2 servers down, and at 300 servers, thousands of hours. Large
fleets size spares as a **percentage** (or by zone), not a constant.

**Forecasting.** `fit_growth()` fits $\log y_t = a + b\,t + s_{t \bmod 12}$ to 36 months of noisy
history by least squares, recovering 4.01%/month growth (true 4.00%) and the December factor
1.32 (true 1.32). `procurement()` then buys quarterly with a 3-month lead time:

![Capacity forecast with procurement](images/capacity_forecast.png)

**What to look at:** the red forecast has a November–December peak on top of 4%/month (60%/year)
growth. The solid green step is usable capacity when you can only order quarterly with a
3-month lead time: each order must cover the maximum demand until the next order can land, so
it overshoots, by **29% more server-months** than an ideal just-in-time plan (dashed: 7,794 vs
6,048). That 29% is the price of lead time and seasonality; cloud elasticity is valuable exactly
because it shrinks this gap (and in the cloud the step can come down after the peak; on your own
hardware it never does).

**When not to over-plan.** Early products with unknown demand should buy elasticity (autoscaling,
on-demand) and measure; forecasting needs history. Plan carefully when lead times are long
(hardware, GPU quotas, regional capacity) or the peak is predictable (retail seasons, launches).

## 12. Design docs, RFCs, ADRs and design reviews

**The problem.** At staff+ most of your leverage is in decisions other people implement; a
decision that lives only in a meeting is re-litigated every quarter. Writing is how decisions scale.

| Artifact | Purpose | Length | Template |
|---|---|---|---|
| **Design doc / RFC** | Think a design through and get it reviewed *before* building | 1–3 pages (mini) to ~10 | `templates/design_doc.md` |
| **ADR** | Record *one* decision, context and consequences; superseded, never edited | 1 page | `templates/adr.md` |
| **Design review** | Find the risks the author cannot see; assign owners | 30–60 min + async comments | `templates/design_review_checklist.md` |

```mermaid
stateDiagram-v2
    [*] --> Draft
    Draft --> InReview: share with every affected team
    InReview --> Draft: substantive objections
    InReview --> Approved: objections resolved or recorded
    Approved --> Implemented
    Implemented --> Superseded: a new ADR replaces the decision
    Superseded --> [*]
```

A good doc has context and scope, **goals and non-goals**, the design, **alternatives
considered** and cross-cutting concerns (the shape Google's design docs use; case study). Non-goals
stop scope fights early; alternatives prove you considered the obvious objection. A doc without
alternatives is an announcement, not a design. **Running a review:** read beforehand; start with
the riskiest area (correctness, then failure, then cost); separate "must fix" from "consider";
end with an owner for every open risk; never redesign live. **As the author:** send the doc to
the likeliest objectors first.

## 13. Technical strategy, migrations and sequencing

A strategy is not a list of projects: it is a **diagnosis** (what is wrong, in numbers), a
**guiding policy** (the principles that choose between options) and **coherent actions** (Richard
Rumelt, *Good Strategy Bad Strategy*, 2011). In engineering: a **north star** for 2–3 years ("any
deploy reaches at most 5% of customers first"); a **phased roadmap** where each phase ships value
and the riskiest assumption is tested in the cheapest phase; and a **migration plan** (strangler
fig, branch by abstraction, expand/contract schemas, CDC + backfill + verification, shadow reads,
cutover with a rollback at every step; code in [`../architecture/`](../architecture/)).

**Sequencing is the principal skill:** each step de-risks the next, the irreversible step comes
last, and the organization can absorb the pace. Figma's scale-out (case study) is the model:
vertical partitioning, then flag-reversible logical sharding, and only then physical sharding.

## 14. Risk, influence and the organization

**Pre-mortems and the risk register.** "A year from now this failed; write down why." Imagining
failure gives people permission to raise risks. Each becomes a row: likelihood (1–5), impact
(1–5), mitigation, owner, trigger; review the top five monthly. Usual suspects: an irreversible
migration, a dependency SLO assumed rather than measured, one person who understands a component,
a capacity cliff, a dangerous manual operation (S3 2017, Knight Capital).

**Influence without authority.** You rarely own the teams doing the work. Write so others can
disagree precisely; bring data (flip points turn opinions into testable beliefs); pre-wire
decisions one-on-one; give credit away; when you lose, **disagree and commit** visibly. Netflix's
"context, not control" (case study) is the same idea at company scale.

**Conway's law.** Systems mirror the communication structure of the organizations that build
them (Conway, 1968); the "inverse Conway manoeuvre" (popularized by *Team Topologies*, Skelton
and Pais, 2019) shapes teams to the architecture you want. A service owned by three teams grows
three sets of assumptions. Naming owners and on-call when you split a service is a staff+ signal.
**Operating reviews** (weekly SLOs, error budgets, cost per unit, incident follow-ups) are where
architecture meets reality.

**Leadership stories.** For "tell me about a system you designed": situation → decision and
alternatives → the trade-off sentence → outcome **in numbers** → what you'd change. Prepare
three: a design you led, a migration you sequenced, and a decision you reversed (and the trigger
that made you). The last is the most convincing evidence of judgement.

## 15. The 100 follow-up questions

Interviewers draw from a surprisingly stable bank. `python principal/mock_interview.py
--followups` prints all 100, grouped into ten themes of ten; each mock draws two for the
wrap-up. Two per theme, to calibrate:

| Theme | Examples |
|---|---|
| Scale & bottlenecks | What breaks first at 10x? Does it fit on one machine? |
| Data & storage | What query does your partition key make expensive? How do you delete a user everywhere? |
| Consistency & correctness | How do retries avoid double-applying? What if you crash between the DB write and the publish? |
| Caching | What is the staleness bound? How do you stop a thundering herd? |
| Reliability & failure | What if this dependency is slow rather than down? What is the blast radius of a bad deploy? |
| Async, messaging & streams | What happens when consumers fall behind? How do you replay after a bug? |
| Multi-region & DR | What are the RPO and RTO? How do you resolve cross-region write conflicts? |
| Security, privacy & abuse | How do you stop scraping? What would an attacker target first? |
| Observability & operations | How would you know before users tell you? How do you detect corruption? |
| Cost, org & evolution | Which lever cuts the bill most? What changes with a team of five? |

Practise answering each in under 90 seconds with the trade-off sentence; the interview check
(section 20) answers 25 of the hardest.

## 16. Red flags that sink candidates at staff+

- **Drawing before agreeing on scope and scale:** you solve the problem you wanted, not theirs.
- **Technology by brand:** "use Kafka" without the property that matters (an ordered,
  replayable, partitioned log).
- **Numbers that are never used**, and **one consistency word for the whole system**.
- **Skipping the hard part:** the load balancer gets ten minutes, double booking gets none.
- **No failure modes until minute 44**, or only "add replicas".
- **Arguing with hints:** hints are rescue attempts; fighting them reads as uncoachable.
- **Over-engineering by default:** active-active multi-region for a 10k-user internal tool. At
  staff+, *not* building something, with numbers, is often the best answer.
- **No ownership or migration story:** an end state with no path from today.

## 17. Case studies

### Amazon: one-way and two-way doors, six-page memos and working backwards
- **Context:** a company that must make many decisions quickly at very large scale.
- **Problem:** large organizations drift toward one heavyweight process for every decision, and
  slides hide weak reasoning behind bullets.
- **What they did:** the 2015 shareholder letter split decisions into Type 1 (one-way doors,
  deliberate) and Type 2 (two-way doors, fast, small groups); the 2016 letter added deciding with
  "around 70%" of the information you wish you had, and "disagree and commit"; the 2017 letter
  describes six-page narrative memos instead of slides. "Working backwards" starts with a press
  release and FAQ. Maps to sections 5 and 12.
- **Trade-off / what it cost:** writing takes days; memo cultures can favour good writers.
- **Lesson for your interviews:** "This is a two-way door, so I'll pick and move on; the
  partition key is a one-way door, so let me slow down."
- **Source:** Jeff Bezos, Amazon shareholder letters (2015, 2016, 2017); C. Bryar and B. Carr,
  *Working Backwards* (2021).

### Google and Uber: design docs and RFCs as the default
- **Context:** large engineering organizations where significant systems start as a reviewed doc.
- **Problem:** catch design problems while they are cheap, and keep a record of *why*.
- **What they did:** Google's informal design docs share a shape: context and scope, goals and
  non-goals, the design, **alternatives considered**, cross-cutting concerns (security, privacy,
  observability), with short "mini" docs for small changes. Uber's RFC process, as described by
  Gergely Orosz, sent every plan to all engineers for comment and scaled from tens to a couple of
  thousand engineers by evolving: one email to everyone became per-domain mailing lists, and the
  questions reviewers kept asking became per-domain templates (SLAs, dependencies, rollout,
  security). Maps to section 12.
- **Trade-off / what it cost:** time to write and review; docs go stale after implementation.
- **Lesson for your interviews:** "I'd write a short doc whose key sections are the non-goals
  and the alternatives we rejected."
- **Source:** Malte Ubl, "Design Docs at Google" (industrialempathy.com, 2020); Gergely Orosz,
  "Scaling Engineering Teams via RFCs: Writing Things Down" (The Pragmatic Engineer blog, 2018).

### Netflix: context, not control
- **Context:** a company that pushes technical decisions to teams and individuals.
- **Problem:** central approval of decisions does not scale and slows teams down.
- **What they did:** the culture deck asks leaders to provide **context** (strategy, metrics,
  assumptions, stakes) instead of **control** (approvals, committees), aiming for "highly aligned,
  loosely coupled" teams. For a principal engineer that is the job: set context so hundreds of
  local decisions come out consistent (section 14).
- **Trade-off / what it cost:** more variance and duplicated effort; requires high trust.
- **Lesson for your interviews:** influence scales through written context (a north star, flip
  points, ADRs with triggers), not through approval gates.
- **Source:** Netflix, "Netflix Culture: Freedom & Responsibility" (2009 deck, Reed Hastings and
  Patty McCord); R. Hastings and E. Meyer, *No Rules Rules* (2020).

### Twitter: the Fail Whale era and the move off the monolith
- **Context:** a fast-growing product built as a Ruby on Rails monolith, known for outages
  ("Fail Whale") during traffic spikes such as major sporting events.
- **Problem:** the architecture could not absorb spikes; adding machines stopped helping.
- **What they did:** after the 2010 World Cup, a multi-year move to JVM-based services split by
  domain (tweets, users, timelines). In 2013 the engineering blog reported a record 143,199
  Tweets per second during a TV broadcast in Japan, against a steady state of roughly 5,700 per
  second, absorbed without the old failures. Maps to section 13 (a phased strategy) and section 11
  (a ~25x peak-to-average spike).
- **Trade-off / what it cost:** years of migration and the operational cost of many services.
- **Lesson for your interviews:** "Size for the spike, not the average; if the architecture
  can't, the fix is a phased migration with a north star, not a rewrite."
- **Source:** Raffi Krikorian, "New Tweets per second record, and how!" (Twitter Engineering
  blog, 2013).

### Figma: sequencing a database scale-out
- **Context:** a single managed Postgres database whose load grew roughly 100x in a few years.
- **Problem:** the largest instance would soon not suffice, and a big-bang move to a new database
  under time pressure was too risky.
- **What they did:** vertical partitioning first (groups of tables to their own databases), then
  in-house horizontal sharding on Postgres: a query-routing proxy, table groups sharing a shard
  key ("colos"), and **logical sharding** behind feature flags (reversible, still one physical
  database) before **physical sharding**. Maps to section 13 (irreversible step last) and section
  5 (a one-way door re-engineered into a series of two-way doors).
- **Trade-off / what it cost:** owning a sharding layer instead of adopting distributed SQL.
- **Lesson for your interviews:** "Make the application shard-aware behind a flag before moving
  any data, so the risky step is small and reversible."
- **Source:** Sammy Steele, "How Figma's databases team lived to tell the scale" (Figma blog,
  2024); Tim Liang, "The growing pains of database architecture" (Figma blog, 2023).

### AWS S3 us-east-1 outage (2017): a capacity tool with no floor
- **Context:** S3 in its largest region, a dependency of many services and customers.
- **Problem:** on 28 February 2017 a playbook command meant to remove a few servers was entered
  incorrectly and removed far more, including capacity of the index and placement subsystems,
  which needed full restarts not done in that region for years. S3 there was impaired for roughly
  four hours; the AWS status dashboard itself depended on S3.
- **What they did:** made the tool remove capacity more slowly and refuse to go below a
  subsystem's minimum capacity, audited other tools, and accelerated splitting the index
  subsystem into cells to cut recovery time. Maps to sections 11 and 14 and the checklist's
  "safety rails".
- **Trade-off / what it cost:** deliberately slower operations.
- **Lesson for your interviews:** "Destructive operations need a floor and a rate limit, and
  recovery time is a design requirement; cells bound it."
- **Source:** AWS, "Summary of the Amazon S3 Service Disruption in the Northern Virginia
  (US-EAST-1) Region" (2017).
- **Full analysis:** [`case_studies/postmortems.md`, incident 7](../case_studies/postmortems.md#7-aws-s3-a-mistyped-command-forced-a-cold-restart-2017-02-28): timeline, contributing factors and every fix.

### Knight Capital (2012): a deployment risk nobody registered
- **Context:** a US market maker deploying new order-routing code to eight servers.
- **Problem:** on 1 August 2012 the code reached only seven of them; a repurposed flag activated
  long-dead functionality on the eighth, which sent millions of unintended orders in about 45
  minutes. The SEC's order puts the loss at more than \$460 million.
- **What they did (lessons drawn by the regulator and industry):** automated, verified deploys;
  no flag reuse; dead-code removal; kill switches and pre-trade risk limits. Maps to section 14
  (a pre-mortem asks "what if the deploy is partial?").
- **Trade-off / what it cost:** the firm needed emergency outside capital within days and was
  acquired the following year.
- **Lesson for your interviews:** "Old and new versions will run side by side, so the design must
  be safe in that state, and there must be a kill switch."
- **Source:** U.S. Securities and Exchange Commission, order in the matter of Knight Capital
  Americas LLC (2013).
- **Full analysis:** [`case_studies/postmortems.md`, incident 3](../case_studies/postmortems.md#3-knight-capital-a-partial-deploy-woke-up-dead-code-2012-08-01): timeline, contributing factors and every fix.

## 18. Principal-level lens

| | Senior | Staff | Principal |
|---|---|---|---|
| **Framing** | Solves the stated problem | Clarifies the real problem and scope | Finds the unstated constraint (cost, org, migration, a one-way door) |
| **Trade-offs** | Names options | Chooses with numbers and failure modes | Sizes the process to reversibility; states flip points and revisit triggers |
| **Cost** | "Use autoscaling" | Monthly \$ by line item | Cost per unit of business value; the lever and its owner |
| **Operability** | Health checks, replicas | SLOs, burn-rate alerts, runbooks | Blast radius by design (cells, safe deploys); recovery time as a requirement |
| **Org / migration** | Not mentioned | Ownership per component | Sequenced migration with the irreversible step last; team boundaries designed |
| **Time horizon** | Launch | One year | Three years: how the decision ages and what it costs to undo |

- **The question behind the question.** "Design a feed" is really "can you find the
  write-amplification problem and price it?"; "make it highly available" is really "do you know
  where outages actually come from?" (deploys and config, more often than hardware).
- **Second-order effects.** A cache cuts DB load and adds an invalidation bug class; a queue
  decouples and adds lag as a new SLI; a microservice split speeds one team and adds a network
  failure mode for all. Name the new failure mode you just bought.
- **How the decision ages.** Year 1 the shard key is free to change; year 3 it costs a quarter.
  Prefer designs whose expensive decisions can be deferred until the data says which way to go.
- **Cost at scale.** At \$200k/month a 20% saving funds about two engineers; at \$4k/month it
  never pays for the engineering time. Spend effort where the dominant line is.
- **Blast radius over availability.** Most large outages are a change reaching everything at
  once. Cells, staged rollouts and fast rollback are worth more than another replica.
- **People are part of the architecture.** Who owns it, who is on call, who understands it. A
  design only one person can operate is a risk-register entry.
- **Not building is a valid design.** A managed service, a cron job, a spreadsheet for v1; say so
  when the numbers support it.

## 19. Practical tips, debugging and common interview mistakes

- **Practise out loud, timed**, with `mock_interview.py` and the scorecard: the gap between what
  you know and what you can say in 45 minutes is what you are training.
- **Keep a numbers card** you can reproduce from memory: seconds per day/month/year, the latency
  ladder, QPS per box for common components, the nines table, prices to an order of magnitude.
- **Write requirements and numbers in a corner of the board** and point at them when you decide.
- **When stuck, return to the requirements:** "which requirement am I serving here?"
- **Debugging a bad mock:** out of time → clarify and estimate ran long (scorecard time table);
  steered → you didn't announce the deep dive; unconvinced interviewer → a choice without its
  "at the cost of" clause.
- **Common mistakes:** a memorized architecture regardless of requirements; "we'll use ML";
  hand-waved consistency; no cost; no migration path; treating the interviewer as an examiner
  rather than a colleague.

## 20. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. What do system-design interviews grade, if not the final architecture?
   <details><summary>Answer</summary>

   Evidence of how you reason as the technical lead: scope, ambiguity, trade-offs, depth,
   communication, driving the clock, operability and cost. A recited design gives no evidence;
   visible, quantified reasoning gives forty minutes of it.

   </details>
2. Give the 45-minute time budget and each phase's exit condition.
   <details><summary>Answer</summary>

   Clarify 5 (features, scale, NFRs agreed); estimate 4 (numbers made a decision); API and data
   6 (access patterns chose keys); high-level 10 (a write and a read walked end to end); deep
   dives 15 (2–3 hard parts, options, a choice); wrap-up 5 (failures, SLOs, cost, 10x).

   </details>
3. State the trade-off template and apply it to a cache in front of the database.
   <details><summary>Answer</summary>

   "X gives us A at the cost of B; we accept because C; we'd revisit if D." "A cache gives sub-
   millisecond reads and ~90% less DB load at the cost of staleness up to the TTL and a new
   invalidation bug class; we accept because profiles tolerate 60 s of staleness; we'd revisit
   if the data became financial."

   </details>
4. Define one-way and two-way doors with two system-design examples each.
   <details><summary>Answer</summary>

   One-way (slow down): shard key of a large table, public API/ID format, the consistency
   promise to users. Two-way (decide fast): cache TTL, instance type, LB algorithm, a flagged
   feature. Many one-way doors can be made two-way for a price (abstraction, versioning, dual-
   write).

   </details>
5. Estimate peak QPS and yearly storage for 200M DAU posting 0.5 times a day at 1 KB.
   <details><summary>Answer</summary>

   100M/day ÷ 86,400 ≈ 1,157/s, ×3 ≈ 3.5k/s peak. 100 GB/day × 365 ≈ 36.5 TB, ×3 replicas ≈ 110
   TB/year. Modest; the fan-out (×200 ≈ 700k inserts/s peak) is the hard part.

   </details>
6. Why is "1 day ≈ 10^5 s" fine, and which errors are not?
   <details><summary>Answer</summary>

   It is 16% off and changes no decision. Not fine: 10x+ errors such as bits vs bytes (8x),
   forgetting replication and the peak factor together (9x), or not dividing by 86,400.

   </details>
7. Size the fleet: 50k QPS peak, 1k QPS/server, 60% target, N+2, three zones surviving a zone at 85%.
   <details><summary>Answer</summary>

   Headroom: ⌈50k/600⌉ + 2 = 86 → 29 per zone. Zone loss: ⌈50k/(2 × 850)⌉ = 30 per zone → 90
   servers; zone loss binds (56% normal, 83% after a zone loss). Two zones would need 118.

   </details>
8. Why does a fixed N+2 not scale to large fleets?
   <details><summary>Answer</summary>

   P(more than 2 of n down) grows with n. At 1% down per server, 60 servers spend 2.2% of hours
   (~196 h/year) with 3+ down. Size spares as a percentage or by failure domain.

   </details>
9. When does a 1- or 3-year commitment beat on-demand?
   <details><summary>Answer</summary>

   A commitment bills every hour, on-demand only used hours, so break-even utilization equals
   the discount factor: ~62% (1-year) and ~40% (3-year) with the illustrative factors in
   `cost_model.py`. Commit the certain baseline; keep peaks on-demand or spot.

   </details>
10. A photo app costs \$220k/month. Where is it, and what do you do?
    <details><summary>Answer</summary>

    73% is CDN egress (6 PB/month), then CDN request fees; compute is ~3%. Levers: fewer bytes
    (−30% ≈ −\$40k), higher hit ratio, negotiated commits. Reserved instances save ~2%: the
    wrong lever.

    </details>
11. Why is cross-AZ transfer large for a replicated log, and how do you cut it?
    <details><summary>Answer</summary>

    RF 3 over 3 zones: ~2/3 (producer→leader) + 2 (followers) + 2/3 per consumer group ≈ 4
    crossings with two groups; 200 MB/s → ~2 PB/month ≈ \$41k. Fix: same-zone fetching
    (KIP-392), zone-aware producers, compression.

    </details>
12. Derive the flip point of a decision matrix for one weight.
    <details><summary>Answer</summary>

    gap(w) = [(A* − Aj) + w(s_k* − s_kj)]/(W + w); the denominator is positive, so the sign is
    linear in w with one root, w = (A* − Aj)/(s_kj − s_k*). Ledger: (72 − 55)/(5 − 2) = 5.67.

    </details>
13. What is a decision matrix for, and how is it misused?
    <details><summary>Answer</summary>

    For making disagreement precise: "X wins unless you weight Y above Z" is a testable belief.
    Misused when weights are tuned after scoring, constraints are treated as weights, correlated
    criteria double-count, or the total is called objective.

    </details>
14. How do you choose the celebrity threshold in a news feed?
    <details><summary>Answer</summary>

    From a budget: if one post may use ~1% of a second of peak fan-out (~700k/s), that is ~7k
    inserts, so ~10k followers. Check reads: users follow few such accounts, so the merge is
    cheap. It is a tunable config: a two-way door.

    </details>
15. The interviewer says "it's up to you". What now?
    <details><summary>Answer</summary>

    Assume, state the consequence, offer to revisit: "I'll assume a 5 s eventual bound, which
    allows async fan-out; if you need strict ordering I'd change X." Never stall or hand the
    choice back.

    </details>
16. How do you pick the deep dive?
    <details><summary>Answer</summary>

    Where the numbers are extreme, where correctness can be lost ("never double-charge"), or
    where the interviewer hinted; announce it with the reason. Never the easy components.

    </details>
17. Staff vs principal answer to "make it highly available"?
    <details><summary>Answer</summary>

    Staff: nines → downtime, dependency composition, timeouts, shedding, zone loss. Principal:
    which users need which availability (degrade browse, protect checkout), and outages mostly
    come from changes, so cells, staged deploys and fast rollback first.

    </details>
18. What goes in a design doc, and which sections matter most?
    <details><summary>Answer</summary>

    Context in numbers, goals and non-goals, requirements, estimates, design, alternatives,
    cross-cutting concerns, rollout/rollback, risks, ownership. Non-goals (prevent scope fights)
    and alternatives (answer the obvious objection) matter most.

    </details>
19. Design doc vs RFC vs ADR?
    <details><summary>Answer</summary>

    A design doc explores a design for review before building; an RFC is a design doc with an
    organization-wide comment process; an ADR records one decision, context and consequences on
    a page and is superseded, never edited.

    </details>
20. What goes into a build-vs-buy TCO?
    <details><summary>Answer</summary>

    Build cost; run cost in people (on-call, upgrades, security: usually dominant); infra;
    opportunity cost; vendor risk and exit cost; differentiation. The `cost_model.py` example
    breaks even only at month 49, if 1.5 FTE suffices.

    </details>
21. What is a pre-mortem, and what does it feed?
    <details><summary>Answer</summary>

    "A year from now this failed; why?" Each answer becomes a risk-register row (likelihood,
    impact, mitigation, owner, trigger) reviewed monthly. It surfaces risks people won't raise
    in an optimistic meeting.

    </details>
22. What does the S3 2017 outage teach about operational tools?
    <details><summary>Answer</summary>

    A mistyped capacity-removal command removed far more servers than intended, and subsystems
    needed restarts not exercised in years. Fixes: rate-limited removal, a minimum-capacity
    floor, cells to bound recovery time.

    </details>
23. How does Conway's law show up in a design interview?
    <details><summary>Answer</summary>

    When you split services, say who owns each and who is on call; a service owned by three
    teams accumulates conflicting assumptions. Shaping teams to the target architecture (inverse
    Conway) is a staff+ point.

    </details>
24. The database hits its ceiling in 18 months. Plan it as a principal.
    <details><summary>Answer</summary>

    Date the ceiling with a forecast; buy time with cheap fixes (indexes, queries, replicas,
    cache); start the long pole (shard-aware application code) now; logical sharding behind a
    flag; physical move last; ADR with triggers; a migration risk register.

    </details>
25. "What would you do with a team of five instead of fifty?"
    <details><summary>Answer</summary>

    Fewer moving parts: a modular monolith on managed services, one database plus replicas, buy
    queues and search, one region with good backups. Keep the one-way doors (data model, IDs,
    API contracts) right and module boundaries clean so splitting later is a two-way door.

    </details>

## 21. Exercises

1. **Break the tiers.** In `cost_model.tiered_cost`, replace `min(remaining, size)` with `size`
   (charge every tier in full). Predict which checks in `principal_check.py` section 1 fail
   (the brute-force and clamp comparisons) and by how much at 5 TB.
2. **Drop the spares.** In `capacity.plan`, delete `+ spares` from `normal`. Which check fails,
   and in what fraction of the 2,000 random cases? Why does the zone-loss case sometimes still
   pass?
3. **Flip the sign.** In `tradeoff_matrix.flip_interval`, swap the branches `slope < 0` and
   `slope > 0`. Watch the flip-point check fail; explain why the tornado check also fails.
4. **Spot instances.** Add a `spot` commitment to `cost_model.py` with a discount and an
   interruption rate that forces recomputation of lost work. Derive the break-even interruption
   rate and add a check that a simulation matches the formula.
5. **Prediction intervals.** Extend `capacity.fit_growth` with bootstrap prediction intervals
   (resample residuals). Check that ~90% of held-out months fall inside the 90% interval on
   synthetic data.
6. **Cells.** Add `cells` to `capacity.plan` (fixed-size cells, each with its own N+1). Plot total
   servers vs cell size and report the blast radius (customers per cell) next to the overhead.
7. **Minimum flip.** Add `min_flip_distance(decision)`: the smallest change in L1 norm of the
   *whole* weight vector that changes the winner. Verify against a grid search on 3-criterion
   decisions.
8. **Record your mocks.** Add `--record` to `mock_interview.py` that appends phase timings and
   scores to `principal/out/mocks.jsonl`, and a `--history` summary of average overrun per phase.
9. **LLM serving estimates.** Add an "LLM chat" scenario to `estimation_drill.py` with tokens per
   request, tokens/s per GPU and \$ per GPU-hour, and output GPUs and \$ per million tokens
   (compare with [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md)).
10. **Design: an ADR.** Your team must choose self-hosted Kafka vs a managed service. Use
    `cost_model.build_vs_buy` and `tradeoff_matrix.py`, and fill in a copy of `templates/adr.md`
    with the flip point and the "revisit when" triggers.
11. **Design: a full mock.** Run `python principal/mock_interview.py --minutes 60`, design the
    problem on paper, fill in `templates/interview_scorecard.md`, then turn it into a one-page
    design doc with `templates/design_doc.md` and review it with
    `templates/design_review_checklist.md`.

## 22. Resources

- Jeff Bezos, Amazon shareholder letters, 2015 (Type 1/Type 2 decisions), 2016 (disagree and
  commit), 2017 (six-page memos).
- Colin Bryar and Bill Carr, *Working Backwards* (2021).
- Malte Ubl, "Design Docs at Google" (2020), industrialempathy.com.
- Michael Nygard, "Documenting Architecture Decisions" (2011): the original ADR format.
- Betsy Beyer et al. (eds.), *Site Reliability Engineering* (Google/O'Reilly, 2016), especially
  the chapters on SLOs and capacity planning: https://sre.google/books/
- Richard Rumelt, *Good Strategy Bad Strategy* (2011).
- Melvin Conway, "How Do Committees Invent?" (1968); Matthew Skelton and Manuel Pais,
  *Team Topologies* (2019).
- Will Larson, *Staff Engineer: Leadership Beyond the Management Track* (2021); Tanya Reilly,
  *The Staff Engineer's Path* (2022).
- AWS, "Summary of the Amazon S3 Service Disruption in the Northern Virginia (US-EAST-1)
  Region" (2017): https://aws.amazon.com/message/41926/
- Amazon Builders' Library (timeouts, retries, shuffle sharding, cell-based architecture):
  https://aws.amazon.com/builders-library/
