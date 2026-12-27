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

<!-- maths -->
> **Maths for this module:** [Fermi estimates](https://github.com/aman1117/math/blob/main/units/README.md#fermi-estimates) (estimates) · [Cost models](https://github.com/aman1117/math/blob/main/units/README.md#cost-models) (the cost model) · [Break-even points](https://github.com/aman1117/math/blob/main/decisions/README.md#break-even-points) (build or buy) · [Exponential growth](https://github.com/aman1117/math/blob/main/exponents_logs/README.md#exponential-growth) (growth) · [Least squares](https://github.com/aman1117/math/blob/main/eigen_svd/README.md#least-squares) (trends) · [Budgets: splitting a total](https://github.com/aman1117/math/blob/main/units/README.md#budgets-splitting-a-total) (budgets) · [Expected loss](https://github.com/aman1117/math/blob/main/decisions/README.md#expected-loss) (risk). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#principal).
<!-- /maths -->

## Files

Each calculator is a header with the documented functions and a small program of the same name that
prints the examples: read `capacity.hpp`, run `./run principal/capacity`.

| File | What it teaches |
|------|-----------------|
| `mock_interview.hpp`, `mock_interview.cpp` | A timed mock: `PROBLEMS` (the 43 designs in `../interviews/` and their hard parts), `SCHEDULE` (the study week of each, from the root README's plan), `PHASES` (budgets, phrases, traps), `PROBES`, `FOLLOW_UPS` (100 in 10 themes), the 7-signal rubric `level_from_scores()`, and `DEEP_DIVE` (the past-project round, section 14). `--seed`, `--minutes 60`, `--problem 17`, `--upto-week 12` (only problems you have reached in the plan), `--studied 01,03,25` (only the ones you list; with both, the union), `--grade`, `--followups`, `--deep-dive`. |
| `framework_visual.cpp` | Terminal walkthrough of the 45-minute framework on a news feed: clock, what you say and draw, the probe, the signal. |
| `estimation_drill.hpp`, `estimation_drill.cpp` | `make_problem()` (seeded problems in six product shapes), `solve()` (DAU → QPS → storage → egress → servers), `grade()` (2x / 10x tolerance), `newsfeed()` (the assumptions of `../interviews/05-news-feed.md`), `celebrity_threshold()`. `--quiz` grades you. |
| `tradeoff_matrix.hpp`, `tradeoff_matrix.cpp` | `Decision`, `flip_interval()` (exact weight range where the winner survives), `brute_flip()`, `tornado()`, `win_probability()` (Monte Carlo). Example: a payments-ledger datastore. |
| `cost_model.hpp`, `cost_model.cpp` | TCO with approximate 2024 us-east-1 list prices: `tiered_cost()`, `compute_cost()` (on-demand vs commitments), `monthly_bill()` for three architectures, `commitment_breakeven()`, `build_vs_buy()`. |
| `capacity.hpp`, `capacity.cpp` | `forecast()`, `fit_growth()` (least squares on log demand + 12 seasonal terms), `plan()` (headroom, N+spares, zone loss under policy B (survivors may reach 85%) or `Policy::A` (survivors stay at the target, as `servers_needed()` in `../estimation/`); which binds), `procurement()`, `overload_probability()`. |
| `principal_check.cpp` | Every calculator vs a hand computation, brute force or simulation: 33 checks, four negative controls (flat-rate egress, a fleet sized on the average, a sign-flipped flip formula, independently drawn chat reads), < 1 s. |
| `make_figures.cpp` → `images/` | Draws the 7 figures below from the code (< 1 s). |
| `templates/` | `design_doc.md` (RFC skeleton), `adr.md` (one decision, door type, revisit triggers), `design_review_checklist.md` (nine areas), `interview_scorecard.md` (7 signals with level-4 anchors, evidence, time check, red flags), `project_deep_dive.md` (the past-project round: structure, probes, impact in numbers). |

### Suggested order

Run everything from the root of the repository. `./run` builds a program first if it has to; after
that, every program here takes less than a second.

1. Read sections 1–2 (what is graded, the framework). Run
   `./run principal/framework_visual` and press Enter through the six phases (~2 min).
2. Read sections 3–4, run `./run principal/estimation_drill`, then drill with
   `--seed 11 --quiz` until you are within 2x in under four minutes.
3. Read sections 5–7. Run `./run principal/tradeoff_matrix`, then change one score in
   `ledger_decision()` (`tradeoff_matrix.hpp`) and run it again to see the flip points move.
4. Read section 8 (the worked interview) slowly, then section 9 (three levels of answer).
5. Read sections 10–11 with the output of `./run principal/cost_model` and
   `./run principal/capacity` open.
6. Run `./run principal/principal_check`: every number in sections 4–11, checked (< 1 s).
7. Read sections 12–16 with the five files in `templates/` open next to them; fill in
   `templates/project_deep_dive.md` for one project and rehearse it with
   `./run principal/mock_interview --deep-dive` (45 min).
8. Read sections 17–19, then do a real mock:
   `./run principal/mock_interview` (45 min), fill in `templates/interview_scorecard.md`, and
   grade yourself with `--grade`. Following the root README's plan? Add `--upto-week W` so the
   draw only includes designs you have studied by week W (or `--studied 01,03,25` for your own
   list): an unread problem is a test of luck, not of practice.
9. Answer the interview check out loud, then do the exercises.

To redraw the pictures: `./run principal/make_figures`.

---

## 1. What system-design interviews actually grade

**The problem.** Candidates prepare as if for an exam with a right answer. Interviewers grade
*evidence of how you would behave as the senior technical person in a room where nobody knows
the answer yet*. A perfect architecture recited from memory gives no evidence; a reasonable one
reached by visible, quantified reasoning gives forty minutes of it. The signals are similar
across companies (the rubric in `mock_interview.hpp` is a synthesis, not any one company's form):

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

![The bar per level on 7 signals](images/level_radar.svg)

**What to look at:** the senior polygon (blue) needs a 3 on scope, depth and communication but
only a 2 on ambiguity, trade-offs, drive and operability: a senior candidate may be steered.
The staff bar (green) is a uniform 3: *nothing* needs rescue. The principal bar (red) adds two
non-negotiable 4s, **scope and trade-offs**, and then *any two more* signals at 4 (the dashed
line is one example: drive and operability); nothing may drop below 3. Principal candidates are
not expected to know more facts than staff candidates, nor to reframe all seven signals in 45
minutes; they are expected to **reframe** the problem where it matters (a 4 means "changed the
framing", for example "the real constraint here is egress cost, not QPS"; the per-signal level-4
anchors are in `templates/interview_scorecard.md`). For senior and staff, `level_from_scores()`
grants a level when at most one signal is one point below its bar and the total meets the bar's
total; staff never takes that point on technical depth or drive, and principal has no slack at
all, so depth cannot be bought back with polish: `--grade 4,4,4,2,4,4,4` and
`--grade 4,2,4,2,4,2,4` read as senior, `--grade 3,2,3,3,4,3,3` as staff, and
`--grade 4,3,4,3,4,3,4` as principal.
The mapping is *monotone*: raising any one score never lowers the level. `principal_check.cpp`
proves it by trying everything: 4 possible scores for each of 7 signals make $4^7 = 16{,}384$ lists
of seven scores.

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
a clock with explicit budgets and exit conditions, which `PHASES` in `mock_interview.hpp` encodes:

![Time allocation in a 45- and a 60-minute interview](images/time_allocation.svg)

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
| Estimate | "Peak reads are ~174k/s, writes ~7k/s, so it's read-heavy 25:1; that says precompute and cache." | Ends every number with a decision. |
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
  request time. If one read is slow 1% of the time, all 200 are fast with probability
  $0.99^{200} = 0.13$, so 87% of the feeds wait for at least one slow read (the tail-at-scale math in
  [`../estimation/`](../estimation/)).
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

**First with numbers.** 500 million people use the product every day (DAU, daily active users) and
each posts 0.4 times a day. That is 500M × 0.4 = 200M posts a day. A day has 86,400 seconds, so
200M / 86,400 = 2,315 posts per second on average (QPS, queries per second), and three times that,
6,944, at the busiest moment.

The whole chain has one multiplication per step (`solve()` in `estimation_drill.hpp`). The brackets
$\lceil x \rceil$ mean "round up to a whole number":

```math
\begin{aligned}
\text{avg QPS} &= \frac{\text{DAU} \times \text{actions per user per day}}{86{,}400} \\
\text{peak QPS} &= \text{avg QPS} \times \text{peak factor} \quad (2\text{-}5\text{ typical for consumer traffic}) \\
\text{storage per year} &= \text{writes per day} \times \text{bytes per write} \times 365 \times \text{replication} \\
\text{egress} &= \text{read QPS} \times \text{bytes per read} \times 8 \ \text{bit/s} \\
\text{servers} &= \left\lceil \frac{\text{peak QPS}}{\text{QPS per server} \times \text{target utilization}} \right\rceil
\end{aligned}
```

The news feed of section 8 (the same assumptions as
[`../interviews/05-news-feed.md`](../interviews/05-news-feed.md)), as printed by
`./run principal/estimation_drill`:

```
News feed numbers used in the worked interview (same assumptions as interviews/05, 500M DAU):
  posts 2,315/s avg, 6,944/s peak; feed loads 57,870/s avg, 173,611/s peak; read:write 25:1
  fan-out on write 462,963 timeline inserts/s avg, 1,388,889/s peak
  timeline cache 6,400 GB raw, 12,800 GB with 2 copies; posts 66 TB/yr with 3 replicas
  celebrity threshold = share of peak fan-out capacity x time window:
    freshness budget: 10% of the fleet for the 5 s SLO   ->   694,444 followers
    isolation budget: 1% of the fleet for 1 s            ->    13,889 followers
  one 100M-follower post pushed = 72 s of the whole fleet's peak budget
```

Every line is a decision: read:write is 25:1 (precompute and cache reads); fan-out on write
costs ~1.4M inserts/s at peak (affordable for an in-memory store sharded over ~130 nodes, ~11k
appends per node per second), but a single 100M-follower account would cost 72 s of that whole
budget, hence the celebrity special case; timelines of 16-byte (post, author) entries are
12.8 TB of RAM for two copies (~130 cache nodes, not thousands); post rows are ~66 TB/year
(sharded storage, not one box). The two threshold lines are one formula with two budgets: share of
the fleet × inserts per second × seconds. 0.10 × 1.39M × 5 = 694k followers and
0.01 × 1.39M × 1 = 14k, a 50x difference: section 8 shows how to choose.

**Safe rounding:** $1 \text{ day} \approx 10^5$ s is 16% off and changes no decision; a
million a day is ~12/s. **The grader** accepts 2x as "on target" and 10x as "right order of
magnitude", which is how interviewers listen. Two slips are worse than rounding: bits vs bytes is 8x
and can change the network link you pick; forgetting to divide by 86,400 is 86,400x and changes the
design. Latency numbers and queueing live in [`../estimation/`](../estimation/).
A drill problem:

```
  chat: 30,000,000 DAU, 42 messages sent per user per day, each read by 1.8 recipients/devices, 200 B per write, 200 B per read, peak x2.5
    writes       14,583/s   reads       26,250/s   read:write 1.8:1
    peak        102,083/s   storage 275.9 TB/yr (x3 replicas)   egress 0.04 Gbit/s
    cache (20% of a day's reads) 91 GB   servers at 60% 35
```

Chat's read:write ratio is small: a message is read only by its recipients (1.2–5 per message in
the drill; 1.8:1 here), against 25:1 for a feed whose posts are read by ~200 followers over many
loads. Reads and writes cannot be estimated independently: each read *is* a delivered write, so
reads = writes × recipients. Sample them separately and you get nonsense such as a "write-heavy"
0.71:1 chat app (in the check's negative control, independent draws do that for 50 of 79 chat
problems). So writes are the design driver: every message is a durable, ordered append, storage
(~276 TB a year with replication) is the line that grows, and egress is negligible. A different
design from the feed, learned in four multiplications. **When not to estimate:** if the interviewer
says "assume it fits", give one sentence of scale and move on.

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
  that because reads outnumber writes 25:1; we'd revisit if average follower count passed ~1,000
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
change. `ledger_decision()` in `tradeoff_matrix.hpp` scores datastores for a new payments ledger
(~2k writes/s); the scores are illustrative judgements:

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

**The flip point, first with numbers.** Take scale headroom, which has weight 3 today. On the other
five criteria Postgres collects $25 + 20 + 15 + 8 + 4 = 72$ weighted points and NewSQL
$25 + 8 + 6 + 6 + 10 = 55$, so Postgres leads by 17. On scale NewSQL scores 5 and Postgres 2, so
every unit of weight wins back 3 points, and the lead is gone at a weight of $17/3 = 5.67$.

**The flip point, derived.** Vary the weight $w_k$ of criterion $k$ with the others fixed. Write
$s_{kj}$ for the score of option $j$ on criterion $k$, and mark today's winner with $\ast$, so
$s_{k\ast}$ is its score. For each option let $A$ be its weighted sum over the other criteria
(above, $A_\ast = 72$ and $A_j = 55$), and let $W$ be their total weight. The winner leads a
challenger $j$ in weighted-average score by

```math
\text{gap}(w_k) = \frac{(A_\ast - A_j) + w_k\,(s_{k\ast} - s_{kj})}{W + w_k}
```

The denominator is positive, so the sign of the gap is the sign of a **linear** function of
$w_k$. A straight line crosses zero **at most once**, here at
$w_k = (A_\ast - A_j)/(s_{kj} - s_{k\ast})$. Two cases never flip: both options score the same on
$k$ (correctness, 5 and 5: no crossing), or the crossing is at a negative weight (reversibility:
$(70 - 64)/(3 - 4) = -6$). `principal_check.cpp` confirms the closed form against a brute-force
weight scan on 241 criteria of 61 decisions (this one and 60 random ones) with 0 mismatches.

![Tornado chart and win probability for the ledger decision](images/decision_tornado.svg)

**What to look at:** left, the tornado: each criterion's weight swung by −50% (blue) and +50%
(red), plotted as Postgres's lead over the runner-up. Every bar stays positive, so no single
±50% change flips the decision; the longest bars (team familiarity, scale headroom) are where
the argument really is. The annotations give the exact flip points. Four weights can flip the
decision, and each must move by 2.67 (today's lead is 8 weighted points, the scores differ by 3):
team familiarity below 1.33 (4 today), scale headroom above 5.67 (3 today), cost below 0.33
(3 today) or multi-region readiness above 4.67 (2 today).
Right, `win_probability()`: you are not sure of the weights, so multiply each by a random factor
$e^Z$, where $Z$ is normal with standard deviation 0.35 (a *log-normal* factor). It is between ×0.70
and ×1.42 about two times out of three, and never negative. Postgres then wins 90% of 20,000 trials;
with an error of 0.75 points (one standard deviation) added to every score as well, 75%. The 21% for
NewSQL is the honest residual risk, which is what a principal reports.

**In a meeting:** agree weights *before* scoring (or people tune them to their favourite);
score independently and discuss the biggest disagreements; report flip points as sentences
(*"Postgres wins unless five-year scale matters nearly twice as much as cost"*), which turns the
meeting into two testable beliefs (growth forecast, hiring plan); record the flip point as the
ADR's "revisit when". **When not to use it:** two-way doors; hard constraints (compliance is a
filter, not a weight); correlated criteria (scale and multi-region both reward NewSQL, so
weighting both double-counts). The total is never objective.

## 7. Depth on demand: choosing the deep dive

**The problem.** If you deep-dive the load balancer, the interviewer will steer you to the hard
part, and you lose the drive signal. Choose yourself: (1) **where the numbers are extreme** (1.4M
inserts/s, a 100M-follower account, 6 PB/month of egress); (2) **where correctness can be lost**
("never", "exactly", "at most" in the requirements); (3) **where the interviewer hinted**. A sample
of `PROBLEMS` in `mock_interview.hpp` (it has all 43; a mock prints them at the deep-dive phase):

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
| 3 (numbers, failure, policy) | "~1.4M inserts/s at peak; lag is the SLI with a 5 s SLO; under backlog we fan out to recently active followers first and let inactive ones be rebuilt on read; accounts above ~700k followers skip fan-out and are merged at read time, which caps any single post at 10% of the fleet for 5 s." |

Staff reaches level 3 on one topic; principal reaches it on two and connects them ("the same
backlog policy protects us in the viral-event failure"). **When not to go deep:** when the
interviewer wants breadth, or the core flow is not yet correct.

## 8. A worked 45-minute interview: design a news feed

This is a transcript-style walkthrough of a strong (staff-to-principal) performance, with the
interviewer's likely probes. The numbers come from `newsfeed()` in `estimation_drill.hpp`; the full
reference design is [`../interviews/05-news-feed.md`](../interviews/05-news-feed.md). Run
`./run principal/framework_visual` for the compressed version.

**[0:00] Interviewer:** Design a news feed, like Twitter's home timeline.

**[0:15] You:** Let me pin down scope and the numbers that drive the design. Users follow other
users; the home feed shows posts from people they follow, newest or lightly ranked. I'd like to
cover posting, following, and loading the feed with pagination. I'll put ads, DMs, search and
the ranking model out of scope, and treat media as a URL to object storage. OK?

**[0:45] Interviewer:** Fine. Ranking is simple, recency plus a few signals.

**[1:00] You:** Scale: I'll assume 500M daily active users, each loads the feed about 10 times a
day and posts about 0.4 times a day; average 200 followees, but a long tail with accounts
followed by tens of millions. Latency: feed load p99 under 300 ms. Freshness: a post shows up
in followers' feeds within about 5 seconds. Availability 99.95% for reads; I care more that the
feed loads than that it is perfectly fresh. A user must see their own post immediately.

**[2:30] Interviewer:** Why does seeing your own post matter?

**[2:40] You:** Because it is the one inconsistency users notice: post something, refresh, it is
not there, post again: duplicates. So read-your-writes for the author, eventual (bounded at
~5 s) for everyone else. That lets me use asynchronous fan-out without a user-visible bug.

*Signal: consistency stated per read path, with the user-visible reason.*

**[3:30] You:** What would make this fail? A celebrity posting (write amplification), a viral
event (traffic spike on both paths), and the fan-out pipeline falling behind. I'll keep those
three in mind.

**[5:00] You (estimation):** Posts: 500M × 0.4 = 200M/day, ~2,300/s average, ~7k/s at a 3x
peak. Feed loads: 500M × 10 = 5B/day, ~58k/s average, ~174k/s peak. So read:write is 25:1; that
says precompute. Fan-out on write: 2,315 posts/s × 200 followers ≈ 463k timeline inserts/s
average, ~1.4M/s peak. Timelines: 800 entries × 16 bytes (post ID and author ID) × 500M users =
6.4 TB, 12.8 TB with two copies: ~130 cache nodes. Post rows at ~300 bytes: 60 GB/day, ~66
TB/year with 3 replicas.

**[8:30] Interviewer:** 1.4 million writes a second sounds like a lot.

**[8:45] You:** For a disk-backed database it is; for an in-memory list store sharded over
~130 nodes it is roughly 11k small appends per node per second, which is comfortable. The real
problem is not the average; it is one account with 100M followers: one post is 100M inserts,
about 72 seconds of the *entire fleet's* peak fan-out budget. That is my first deep dive.

*Signal: the estimate produced the deep dive. Nobody had to ask.*

**[9:00] You (API):**

```
POST /v1/posts        {text, media_ids[], idempotency_key}   -> {post_id, created_at}
GET  /v1/feed?cursor=<opaque>&limit=20                        -> {posts[], next_cursor}
POST /v1/follows      {followee_id}                           -> 204
```

Cursor pagination, not offsets, because the feed changes under the reader. The client generates
the idempotency key so a retried POST cannot create two posts.

**[11:00] You (data):** `posts(post_id PK, author_id, created_at, body, media)`, with time-ordered
IDs so that sorting by ID is sorting by time ([`../partitioning/`](../partitioning/), Snowflake
IDs), sharded by `author_id` with the logical shard embedded in the ID, so a profile is one
shard and a lookup by ID needs no directory. `follows` stored twice: by follower (whom do I follow) and by
followee (who follows me, used by fan-out), each sharded by its first column. Timelines: a
bounded list of ~800 (post ID, author ID) entries per user in an in-memory store, sharded by user ID.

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
    PS --> PDB[("Posts DB<br/>sharded by author_id")]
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
user's ID list, merges in recent posts from any celebrities they follow, hydrates the top 20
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
everyone (merge followees' recent posts at read time), (C) hybrid. A costs up to 100M inserts per
celebrity post and makes their followers' feeds lag behind everyone else's. B makes every read
a 200-way scatter-gather at 174k reads/s, so ~35M sub-reads/s and a p99 dominated by the slowest
shard. Hybrid: push for accounts under a threshold, pull for accounts above it. Hybrid gives us
cheap reads for the 99%+ case at the cost of a merge step and two code paths; I accept that
because the merge is over a handful of celebrity accounts per user; I'd revisit if the
threshold had to drop so low that most users follow many pull accounts.

**[29:00] Interviewer:** How do you pick the threshold?

**[29:10] You:** From a budget, not by taste. The threshold is the share of peak fan-out
capacity one post may use, times the time it may use it for: $F = s \cdot C \cdot T$. The SLO
that binds is freshness, 5 s, so if one post may use 10% of the ~1.4M inserts/s for 5 s, that is
~700k followers: push below roughly 500k–1M, pull above, a few thousand pull accounts. A stricter
isolation budget, 1% for 1 s, would give ~14k followers: fan-out never visibly competes, but
orders of magnitude more accounts become pull and a typical user would merge many more of them per
load. So I'd start from the freshness budget, then check the read side: how many pull accounts
does a typical user follow? If it's around 20, the merge is ~20 in-process cache reads, fine.
Both numbers are measurable, so the threshold is a config value tuned from dashboards, a
two-way door.

*Signal: a policy derived from a budget, the budget chosen from the binding SLO, and explicitly
reversible.*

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
build the timeline by pulling once (~200 reads) and mark them active. That is one of the main
cost levers in what we've drawn (media delivery, which I put out of scope, would
dwarf it: in the full design of `05-news-feed.md` the media CDN is ~60% of the bill).

*Signal: cost raised unprompted, with the mechanism.*

**[40:00] You (wrap-up):** SLOs: feed p99 < 300 ms at 99.95%; posts visible to followers within
5 s for 99% of posts; alerts on burn rate of both (see [`../observability/`](../observability/)).
Top risks: fan-out lag during viral events, and hot keys. Cost: the posts DB and the timeline
cache dominate, then the feed servers; the fan-out workers are small. The posts DB's lever is
consolidation: 66 TB over its 192 hosts (64 primaries × 3, `05-news-feed.md`) is ~350 GB each, so
pack the 4,096 logical shards onto fewer, larger primaries if the miss and write rates allow;
moving posts older than ~30 days to object storage matters only once storage per host grows. The
timeline cache's lever is the inactive-user policy. At 10x I would split ranking into its own
service with a candidate-generation step, and shard the follower graph more finely. If I had
another week, I'd load-test the celebrity merge path, because it is the only read path that
fans out.

**[44:00] Interviewer:** Thanks, that's time.

Why it is strong: scope cut in minute one, consistency per path, every estimate used, the hard
part chosen from the numbers, three level-3 deep dives, cost and failure unprompted, the clock
never rescued. Why it reads as *principal*: the celebrity threshold derived from a budget and
made a two-way door, and inactive users identified as a main cost lever in scope.

## 9. Same question, three levels of answer

None of the senior answers is wrong; each is *incomplete* in the way that caps the level.

**"How would you make this service highly available?"**
- *Senior:* "Several instances across three zones behind a load balancer, a replicated database
  with failover, health checks."
- *Staff:* "99.95% is ~4.4 hours a year. Three serial dependencies at 99.9% compose to ~99.7%,
  so we need fallbacks or the SLO is impossible. Timeouts, retry budgets, shedding; survive a
  zone loss with the survivors at 85% (policy B), or 1.5x the fleet if p99 must hold through it."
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
is four multiplications (`monthly_bill()` in `cost_model.hpp`): instance-hours, GB-months, GB
transferred at a *tiered* rate, and requests. `PRICES` holds **approximate 2024 us-east-1 list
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

![Monthly bill by category for three architectures](images/cost_breakdown.svg)

**What to look at:** three different dominant lines. The URL shortener is compute-bound (72%), so a
3-year commitment cuts its bill by 43% (\$3.8k → \$2.2k). The photo service is 73% CDN egress (10M
users × 100 views/day × 30 days × 200 KB = 6 PB/month); committing on compute saves 2%, while
shrinking images by 30% would save ~\$40k. The event pipeline is 55% **cross-AZ transfer**: 200
MB/s replicated to two other zones and read by two consumer groups crosses zone boundaries
$2/3 + 2 + 2 \times 2/3 = 4$ times per byte, ~2 PB a month at \$0.02/GB. Why 2/3: a random one of
three zones is a different one 2 times out of 3. That is the chance that a producer sits in another
zone than the leader, and the same for each of the two consumer groups; the two followers are
always in the other two zones. Rack-aware consumers that fetch from a same-zone replica (Kafka's
KIP-392) remove the consumer share.

**Tiered pricing.** Egress is charged like a tax bracket: every GB pays the price of the tier it
falls in (`tiered_cost()`).

| GB in the month | \$ per GB to the internet |
|---|---|
| the first 10,000 | 0.09 |
| the next 40,000 | 0.085 |
| the next 100,000 | 0.07 |
| everything above 150,000 | 0.05 |

So 1 PB (1,000,000 GB) in a month costs

```math
10{,}000 \times 0.09 + 40{,}000 \times 0.085 + 100{,}000 \times 0.07 + 850{,}000 \times 0.05 = \$53{,}800
```

A flat first-tier price would say \$90,000 (+67%); `principal_check.cpp` uses that as a negative
control against a GB-by-GB brute force.

**Commitments.** A reservation is billed for every hour; on-demand only for the hours used. If you
need the server a share $u$ of the time, on-demand costs $u$ × its hourly rate per hour of the
month. The reservation costs a fraction $f$ of that rate for every hour. They are equal at $u = f$,
the break-even utilization: 62% for the 1-year and 40% for the 3-year factor used here. Commit for
the baseline you will surely run for the term; keep the peak on-demand (or spot, for interruptible
work).

![Commitment break-even and build vs buy](images/cost_decisions.svg)

**What to look at:** left, the on-demand line crosses the 3-year line at 40% and the 1-year line at
62% of the month: a server needed only during business hours (~35%) should stay on-demand. Right,
build vs buy for a component a vendor sells for \$45k/month: building takes 3 engineer-years (a
team of 3 for a year, \$750k by month 12), then 1.5 engineers plus \$8k/month of infrastructure,
i.e. \$39,250/month. After month 12 the two curves are straight lines, and they meet where
$750{,}000 + 39{,}250 (m - 12) = 45{,}000 m$, at $m = 48.5$. So building only pays back at **month
49**, and only if the 1.5-FTE estimate holds. That assumes the product can wait a year without the
capability. If it cannot, you pay the vendor *during* the build too (`.vendor_during_build = true`
in `build_vs_buy()`, the dashed line): \$540k more up front, recovered at \$5,750/month, so the
break-even moves to **month 143, almost 12 years**, past any planning horizon. The real decision
variables are the run cost (people, not servers), whether the product can wait, and whether the
component is differentiating.

**Build-vs-buy TCO:** people to build *and run* (on-call, upgrades, patches: the forgotten
line), infra, opportunity cost, vendor risk, exit cost, and whether it differentiates. Build what
differentiates. **When not to model in detail:** in an interview, spend one minute on the
dominant line and its lever.

## 11. Capacity planning and forecasting

**The problem.** Capacity is bought before demand arrives, sized for the peak, and padded for
failures; each padding term is a cost you should name. The sizing rule (`plan()` in `capacity.hpp`):

```math
\text{servers} = \left\lceil \frac{\text{peak}}{\text{per-server capacity} \times \text{target utilization}} \right\rceil + \text{spares}
```

then rounded up to an equal number of servers per zone (not necessarily an even number: month 6
of `./run principal/capacity` needs 61 per zone, 183 in total). If you promise to survive a
zone loss, decide what the survivors may do when one of the $z$ zones is gone. There are two
defensible policies, the same two as [`../estimation/`](../estimation/) section 12
(`servers_needed`), and you must say which one you use:

- **Policy A, keep the SLO-safe utilization after losing a zone:** the $z - 1$ surviving zones
  still run at the target. They must hold the whole load between them, so each zone is built for
  $1/(z-1)$ of it, and you buy $z$ such zones: $z/(z-1)$ of the no-loss fleet, **1.5×** for 3
  zones, **2×** for 2. In servers (`plan()` with `.policy = Policy::A`) that is
  $z \lceil \text{base}/(z-1) \rceil$ + spares, where "base" is the rounded-up fraction in the rule
  above: the servers you need before any spares.
- **Policy B, accept an emergency utilization during a zone loss** (85% here, above the target
  but below the knee, for the hours a zone is down): the fleet is the larger of "headroom +
  spares" and "the survivors carry peak at 85%", spread evenly across zones (`plan()`'s default).

Use **policy A** when the latency SLO must hold during a zone loss (user-facing tiers whose knee is
close to the target, or when a zone outage can last days), and **policy B** when a few hours of
degraded p99 during a rare zone outage is acceptable and the difference is real money; pair policy
B with load shedding and retry budgets, because 83% leaves little room for a retry storm. The rest
of this section and question 7 show both. Per-server capacity is the throughput at the latency
SLO's knee from a load test (not the throughput at 100% CPU; see the hockey stick in
[`../estimation/`](../estimation/)).

```
4. The headroom tax at 50,000 QPS peak (1,000 QPS per server):
   no headroom, N+0, 1 zone                               50 servers (headroom + spares)
   60% target, N+0, 1 zone                                84 servers (headroom + spares)
   60% target, N+2, 1 zone                                86 servers (headroom + spares)
   60% target, N+2, 3 zones, policy B (85% after loss)    90 servers (zone loss; 83% after a zone loss)
   60% target, N+2, 2 zones, policy B (85% after loss)   118 servers (zone loss; 85% after a zone loss)
   60% target, N+2, 3 zones, policy A (60% after loss)   128 servers (zone loss, policy A; 58% after a zone loss)
   60% target, N+2, 2 zones, policy A (60% after loss)   170 servers (zone loss, policy A; 59% after a zone loss)
```

Policy A: $\lceil 50\text{k}/600 \rceil = 84$; $3 \times \lceil 84/2 \rceil = 126$; + 2 = **128**.
Policy B: headroom $84 + 2 = 86$ → 29 per zone; zone loss $\lceil 50\text{k}/(2 \times 850) \rceil = 30$
per zone → **90** (zone loss binds). Policy A costs 38 more servers (42%) to keep p99 inside the
SLO during the outage.

![The headroom tax and N+k at scale](images/headroom_tax.svg)

**What to look at:** left, the 60% utilization target is the expensive term (50 → 84 servers);
N+2 adds 2; surviving a zone loss with 3 zones under policy B adds 4 more and becomes *the binding
constraint* above ~57% target utilization (the red line goes flat at 90), so raising the target
further buys nothing. Policy A (dashed) never goes flat: the survivors run at the target, so it
pays 1.5x at every target (128 at 60%), and it only drops below policy B from 87%, where
policy B's "emergency" 85% would be *below* the normal target. With only 2 zones, surviving one
costs 118 servers under policy B (170 under A): each zone must carry the whole peak. That is the
quantitative reason to deploy in three zones rather than two. Right, a fixed N+2
does not scale: with each server down 1% of hours, a 60-server fleet spends 2.2% of hours (~196
hours a year) with more than 2 servers down, and at 300 servers, thousands of hours. Large
fleets size spares as a **percentage** (or by zone), not a constant.

**Where the 2.2% comes from.** Suppose the 60 servers fail independently. Exactly $i$ of them are
down with probability $\binom{60}{i} \times 0.01^i \times 0.99^{60-i}$, where $\binom{60}{i}$ is the
number of ways to choose which $i$. That is 0.547 for none, 0.332 for one and 0.099 for two, so
$1 - 0.547 - 0.332 - 0.099 = 0.022$ is left for three or more (`overload_probability()`).

**Forecasting.** Growth multiplies: 4% a month means × 1.04 every month. A logarithm turns
multiplying into adding, so the logarithm of the demand grows along a straight line. `fit_growth()`
therefore fits $\log y_t = a + b t + s_{t \bmod 12}$ to 36 months of noisy history. Here $y_t$ is the
peak of month $t$, $a$ the starting level, $b$ the growth ($e^b - 1$ is the 4%), and $s$ holds one
number per calendar month, highest for December. *Least squares* means: choose them so that the
squared errors add up to as little as possible. The fit recovers 4.01%/month growth (true 4.00%) and
the December factor 1.32 (true 1.32). `procurement()` then buys quarterly with a 3-month lead time:

![Capacity forecast with procurement](images/capacity_forecast.svg)

**What to look at:** the red forecast has a November–December peak on top of 4%/month (60%/year)
growth. The solid green step is usable capacity when you can only order quarterly with a 3-month
lead time: each order must cover the maximum demand until the next order can land, so it
overshoots, by **29% more server-months** than an ideal just-in-time plan (dashed). A server-month
is one server kept for one month: added up over the 24 months, 7,794 are bought and 6,048 needed.
That 29% is the price of lead time and seasonality; cloud elasticity is valuable exactly because it
shrinks this gap (and in the cloud the step can come down after the peak; on your own hardware it
never does).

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
failure gives people permission to raise risks. Each becomes a row: likelihood (1–5), impact (1–5),
mitigation, owner, trigger; rank the rows by likelihood × impact and review the top five monthly
(the scores only put risks in order; they are not probabilities or dollars). Usual suspects: an
irreversible migration, a dependency SLO assumed rather than measured, one person who understands a
component, a capacity cliff, a dangerous manual operation (S3 2017, Knight Capital).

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

**The past-project deep dive round.** Many staff+ loops include a round where you bring the
system ("walk me through the most complex system you designed"), and recruiters will usually
confirm whether yours does (section 4 of [`../interviews/`](../interviews/README.md) lists the
question to ask). It is graded on the same seven signals, but the evidence is your past, so the
failure modes differ: "we" for every decision (the interviewer cannot tell what you did), no
numbers before and after, a single option ever considered, and "nothing went wrong".
`templates/project_deep_dive.md` is the structure: a one-sentence frame, context in numbers, the
architecture with *your* boxes marked, the hard decision with rejected alternatives and who
disagreed, execution and what broke, impact in numbers, reflection.
`./run principal/mock_interview --deep-dive` runs it against a 45-minute clock (3 + 5 + 8 +
10 + 8 + 6 + 5 minutes) and draws one probe per phase ("Which part did you personally design?",
"Who disagreed?", "How do you know it worked?"). **Quantifying impact** is where most answers are
weak: give the baseline and the measurement window ("p99 900 → 250 ms over the following
quarter"), attribute honestly when other changes shipped at the same time, convert to money or
people-time where you can (\$/month, on-call pages/week, engineer-weeks saved), and say what you
could not measure. Prepare two or three projects; the one you pick should be the one where you
made the contested decision, not the most famous system you touched.

## 15. The 100 follow-up questions

Interviewers draw from a surprisingly stable bank. `./run principal/mock_interview --followups`
prints all 100, grouped into ten themes of ten; each mock draws two for the wrap-up. Two per theme,
to calibrate:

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
(section 20) answers 26 of the hardest.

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

- **Practise out loud, timed**, with `./run principal/mock_interview` and the scorecard: the gap
  between what you know and what you can say in 45 minutes is what you are training.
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

1. [Senior] What do system-design interviews grade, if not the final architecture?
   <details><summary>Answer</summary>

   Evidence of how you reason as the technical lead: scope, ambiguity, trade-offs, depth,
   communication, driving the clock, operability and cost. A recited design gives no evidence;
   visible, quantified reasoning gives forty minutes of it.

   **Follow-up:** The interviewer gives no feedback and seems bored at minute 20. What do you do? — Check in with a proposed default ("I'd like to go deep on the fan-out path because it drives cost; or is there a part you'd rather see?"). Silence is not a signal that you are wrong; it may be a test of drive, and an explicit choice with a reason is the evidence they need either way.

   </details>
2. [Senior] Give the 45-minute time budget and each phase's exit condition.
   <details><summary>Answer</summary>

   Clarify 5 (features, scale, NFRs agreed); estimate 4 (numbers made a decision); API and data
   6 (access patterns chose keys); high-level 10 (a write and a read walked end to end); deep
   dives 15 (2–3 hard parts, options, a choice); wrap-up 5 (failures, SLOs, cost, 10x).

   **Follow-up:** The interviewer pulls you into a deep dive at minute 8, before any estimates. Do you follow? — Yes: follow the interviewer over the clock, but park the skipped phases in one sentence ("I'll assume ~170k reads/s; I'll come back to the API") and fold the missing numbers into the deep dive where they are needed, so the decisions still rest on them.

   </details>
3. [Senior] State the trade-off template and apply it to a cache in front of the database.
   <details><summary>Answer</summary>

   "X gives us A at the cost of B; we accept because C; we'd revisit if D." "A cache gives sub-
   millisecond reads and ~90% less DB load at the cost of staleness up to the TTL and a new
   invalidation bug class; we accept because profiles tolerate 60 s of staleness; we'd revisit
   if the data became financial."

   **Follow-up:** Your D clause says "if the data became financial". How would anyone notice that moment? — Make D observable: tie it to a schema or product change that must pass review (a new field tagged "monetary" or a new consumer with a consistency requirement) and record it in the ADR's "revisit when", so the trigger is checked by process, not memory.

   </details>
4. [Senior] Define one-way and two-way doors with two system-design examples each.
   <details><summary>Answer</summary>

   One-way (slow down): shard key of a large table, public API/ID format, the consistency
   promise to users. Two-way (decide fast): cache TTL, instance type, LB algorithm, a flagged
   feature. Many one-way doors can be made two-way for a price (abstraction, versioning, dual-
   write).

   **Follow-up:** Name a decision that starts as a two-way door and becomes one-way over time. — An internal event schema: free to change with one consumer, a coordinated migration with twenty. The principal move is to notice the door closing (consumer count, data volume) and version or contract-test it before it shuts.

   </details>
5. [Senior] Estimate peak QPS and yearly storage for 200M DAU posting 0.5 times a day at 1 KB.
   <details><summary>Answer</summary>

   100M/day ÷ 86,400 ≈ 1,157/s, ×3 ≈ 3.5k/s peak. 100 GB/day × 365 ≈ 36.5 TB, ×3 replicas ≈ 110
   TB/year. Modest; the fan-out (×200 ≈ 700k inserts/s peak) is the hard part.

   **Follow-up:** Followers are Zipf-distributed and big accounts post more. Is ×200 still right? — No: the average hides the head. If the top 1,000 accounts average 20M followers and post 5 times a day, they alone generate 10^11 inserts/day (~1.2M/s), more than the average-based figure, which is why you size fan-out for the head and pull the celebrities (`../interviews/05-news-feed.md` section 2).

   </details>
6. [Senior] Why is "1 day ≈ 10^5 s" fine, and which errors are not?
   <details><summary>Answer</summary>

   It is 16% off and changes no decision. Not fine: errors of 8x and more, such as bits vs bytes
   (8x), forgetting replication and the peak factor together (9x), or not dividing by 86,400
   (86,400x).

   **Follow-up:** Several 16% roundings compound. When does that matter? — Errors multiply: five of ~16%, all in the same direction, give $1.16^5 = 2.1$, about 2x, the edge of "on target". Independent errors rarely all point the same way, so it is usually less. It matters only at a decision boundary (a fleet that "just fits" one box or one primary). Then redo that one number exactly and say which way the error leans.

   </details>
7. [Staff] Size the fleet: 50k QPS peak, 1k QPS/server, 60% target, N+2, three zones surviving a zone at 85%.
   <details><summary>Answer</summary>

   The question fixes policy B (survivors may reach 85%). Headroom: ⌈50k/600⌉ + 2 = 86 → 29 per
   zone. Zone loss: ⌈50k/(2 × 850)⌉ = 30 per zone → **90** servers; zone loss binds (56% normal,
   83% after a zone loss). Two zones would need 118. Under policy A (survivors stay at 60%, the
   SLO-safe target): 3 × ⌈84/2⌉ + 2 = **128** (58% after a zone loss), the number
   [`../estimation/`](../estimation/) section 12 gives. Say which you mean: A when p99 must hold
   through a zone outage (user-facing, knee near the target, outages that last days), B when a
   few hours of degraded latency are acceptable and 38 servers (42%) are real money.

   **Follow-up:** A zone loss coincides with a 2x retry storm. Does the fleet survive? — No: 100k QPS on 60 surviving servers is 167% of capacity. Static capacity cannot cover correlated failures; you need retry budgets and load shedding so offered load stays near 50k ([`../reliability/`](../reliability/)), which is cheaper than doubling the fleet.

   </details>
8. [Staff] Why does a fixed N+2 not scale to large fleets?
   <details><summary>Answer</summary>

   P(more than 2 of n down) grows with n. At 1% down per server, 60 servers spend 2.2% of hours
   (~196 h/year) with 3+ down. Size spares as a percentage or by failure domain.

   **Follow-up:** The binomial assumes independent failures. What breaks that, and what then? — Shared racks, power, a bad kernel rollout or a deploy take servers down together, so the tail is much fatter than binomial. Size spares by failure domain (a rack, a zone, a deploy wave) and cap how much a change can take out at once.

   </details>
9. [Senior] When does a 1- or 3-year commitment beat on-demand?
   <details><summary>Answer</summary>

   A commitment bills every hour, on-demand only used hours, so break-even utilization equals
   the discount factor: ~62% (1-year) and ~40% (3-year) with the illustrative factors in
   `cost_model.hpp`. Commit the certain baseline; keep peaks on-demand or spot.

   **Follow-up:** Growth is uncertain: 4%/month ± 3%. How much do you commit? — Commit to the low end of the forecast's trough for the term (the capacity you would run even in the pessimistic case), and buy flexible commitments (instance-family or spend-based) so a migration does not strand them; the regret of under-committing is a few percent of the bill, of over-committing the whole unused reservation.

   </details>
10. [Staff] A photo app costs \$220k/month. Where is it, and what do you do?
    <details><summary>Answer</summary>

    73% is CDN egress (6 PB/month), then CDN request fees; compute is ~3%. Levers: fewer bytes
    (−30% ≈ −\$40k), higher hit ratio, negotiated commits. Reserved instances save ~2%: the
    wrong lever.

    **Follow-up:** Finance asks for −30% in a quarter without hurting quality. Sequence it. — Bytes first (AVIF/WebP at displayed sizes, ~30–50% on images, shippable behind a flag per client version), then a negotiated CDN commit on the now-smaller volume, then request fees (longer client cache lifetimes). Measure quality with a guardrail metric (decode errors, engagement) per step.

    </details>
11. [Staff] Why is cross-AZ transfer large for a replicated log, and how do you cut it?
    <details><summary>Answer</summary>

    RF 3 over 3 zones: ~2/3 (producer→leader) + 2 (followers) + 2/3 per consumer group ≈ 4
    crossings with two groups; 200 MB/s → ~2 PB/month ≈ \$41k. Fix: same-zone fetching
    (KIP-392), zone-aware producers, compression.

    **Follow-up:** Why not put all three replicas in one zone to save the \$41k? — Then a zone loss loses every copy at once, so `acks=all` no longer means durable; the cross-AZ replication bill is the price of surviving a zone. Cut the consumer share (same-zone fetch) and bytes (compression), not the replica placement.

    </details>
12. [Staff] Derive the flip point of a decision matrix for one weight.
    <details><summary>Answer</summary>

    With ∗ the winner and $j$ a challenger, the winner leads by
    $[(A_\ast - A_j) + w (s_{k\ast} - s_{kj})]/(W + w)$. The denominator is positive, so the sign is
    that of a straight line in $w$, with at most one root: $w = (A_\ast - A_j)/(s_{kj} - s_{k\ast})$.
    Ledger: $(72 - 55)/(5 - 2) = 5.67$. No flip if both score the same on that criterion or the
    root is negative.

    **Follow-up:** Two weights move together (scale and multi-region both rise with growth). What then? — The flip set becomes a line in weight space, not a point; scan the joint change (or compute the minimum-norm weight change that flips the winner, exercise 7) and report it as one belief: "Postgres wins unless growth makes scale and multi-region both matter much more than today", with the joint numbers.

    </details>
13. [Staff] What is a decision matrix for, and how is it misused?
    <details><summary>Answer</summary>

    For making disagreement precise: "X wins unless you weight Y above Z" is a testable belief.
    Misused when weights are tuned after scoring, constraints are treated as weights, correlated
    criteria double-count, or the total is called objective.

    **Follow-up:** The team's favourite option loses the matrix. They change the weights. How do you stop that without overruling them? — Agree weights before scoring and write them down; when someone wants to change one afterwards, show the flip point and ask for the evidence that the weight really is above it. That turns a preference into a claim the group can check.

    </details>
14. [Staff] How do you choose the celebrity threshold in a news feed?
    <details><summary>Answer</summary>

    From a budget: $F = s \cdot C \cdot T$, the share of peak fan-out capacity one post may use
    times how long. With the freshness SLO binding (5 s) and 10% of ~1.4M inserts/s, $F \approx$
    700k followers; a stricter 1%-for-1-s isolation budget gives ~14k. The threshold is linear in
    the budget, so pick the budget from the SLO that binds, then check reads: users follow ~20
    pull accounts, so the merge is cheap. It is a tunable config: a two-way door.

    **Follow-up:** During the World Cup final, 300 pull-mode accounts post in the same minute. What breaks? — Not fan-out (pull costs one append each) but the read side: each `recent:{author}` list becomes a hot key at up to ~174k reads/s (≈35k/s at 20% follower reach). An in-process L1 with a ~1 s TTL turns that into ~one fetch per feed server per second per key; raise the push threshold temporarily (push more of these accounts, taking load off the read side) only if fan-out has headroom.

    </details>
15. [Senior] The interviewer says "it's up to you". What now?
    <details><summary>Answer</summary>

    Assume, state the consequence, offer to revisit: "I'll assume a 5 s eventual bound, which
    allows async fan-out; if you need strict ordering I'd change X." Never stall or hand the
    choice back.

    **Follow-up:** Your assumption later turns out to be the opposite of what they wanted. Recover. — Say which decisions depended on it and change exactly those ("strict ordering moves fan-out onto a per-user sequence; the rest stands"). Recovering visibly and precisely is itself the ambiguity signal.

    </details>
16. [Senior] How do you pick the deep dive?
    <details><summary>Answer</summary>

    Where the numbers are extreme, where correctness can be lost ("never double-charge"), or
    where the interviewer hinted; announce it with the reason. Never the easy components.

    **Follow-up:** You have time for one deep dive and two candidates: the 100M-follower fan-out and payment-grade idempotency of posting. Which? — The one that the requirements make costly to get wrong; for a feed, fan-out (it drives cost, freshness and the design's shape), and say in one sentence how idempotency is handled (client key, dedupe table) so it is not left as a gap.

    </details>
17. [Principal] Staff vs principal answer to "make it highly available"?
    <details><summary>Answer</summary>

    Staff: nines → downtime, dependency composition, timeouts, shedding, zone loss. Principal:
    which users need which availability (degrade browse, protect checkout), and outages mostly
    come from changes, so cells, staged deploys and fast rollback first.

    **Follow-up:** The business insists on 99.99% for everything. How do you respond? — Price it: show what the extra nine costs per path (a second region, cells, on-call) against the revenue at risk per minute of each path, and propose 99.99% for checkout and login and 99.9% with graceful degradation elsewhere; let the business choose with the numbers.

    </details>
18. [Senior] What goes in a design doc, and which sections matter most?
    <details><summary>Answer</summary>

    Context in numbers, goals and non-goals, requirements, estimates, design, alternatives,
    cross-cutting concerns, rollout/rollback, risks, ownership. Non-goals (prevent scope fights)
    and alternatives (answer the obvious objection) matter most.

    **Follow-up:** Your doc gets 80 comments in two days. How do you converge? — Triage into must-fix (correctness, safety), decisions (each with an owner and a deadline) and preferences (acknowledge, do not act); hold one meeting on the top disagreement only, and record the outcome as an ADR so it is not re-litigated.

    </details>
19. [Senior] Design doc vs RFC vs ADR?
    <details><summary>Answer</summary>

    A design doc explores a design for review before building; an RFC is a design doc with an
    organization-wide comment process; an ADR records one decision, context and consequences on
    a page and is superseded, never edited.

    **Follow-up:** A new team wants to reverse ADR-12 (author gone, "revisit when" never written)
    and three other teams depend on it. What do you require before superseding it, and how do you
    stop every ADR being relitigated? — A new ADR that restates the original context from the
    record, names which assumption changed with evidence (a number, an incident, a cost), lists
    the dependents and their migration cost, and is reviewed by them. Make "revisit when"
    triggers mandatory going forward: an ADR is reopened when a trigger fires or new evidence
    appears, not because the team changed. Reversing a one-way door also needs a migration plan.

    </details>
20. [Principal] What goes into a build-vs-buy TCO?
    <details><summary>Answer</summary>

    Build cost; run cost in people (on-call, upgrades, security: usually dominant); infra;
    opportunity cost; vendor risk and exit cost; differentiation; and whether the product can
    wait for the build. The `cost_model.hpp` example breaks even only at month 49 if 1.5 FTE
    suffices and nothing is bought meanwhile; if the vendor must run during the 12-month build
    (`.vendor_during_build = true`), the extra \$540k pushes break-even to month 143, ~12 years.

    **Follow-up:** The vendor raises prices 40% in year 2. Was "buy" wrong? — Not necessarily: re-run the break-even with the new price and the exit cost. If the component is not differentiating, the right move is often to negotiate with a credible exit plan (an abstraction layer, a data export) rather than to build; the time to have priced that was the original ADR's "revisit when".

    </details>
21. [Staff] What is a pre-mortem, and what does it feed?
    <details><summary>Answer</summary>

    "A year from now this failed; why?" Each answer becomes a risk-register row (likelihood,
    impact, mitigation, owner, trigger) reviewed monthly. It surfaces risks people won't raise
    in an optimistic meeting.

    **Follow-up:** The register has 40 rows and nobody reads it. Fix it. — Rank by likelihood × impact, keep the top five in the monthly review with owners and dated triggers, and close or accept the rest explicitly; a risk without an owner and a trigger is a worry, not a managed risk.

    </details>
22. [Staff] What does the S3 2017 outage teach about operational tools?
    <details><summary>Answer</summary>

    A mistyped capacity-removal command removed far more servers than intended, and subsystems
    needed restarts not exercised in years. Fixes: rate-limited removal, a minimum-capacity
    floor, cells to bound recovery time.

    **Follow-up:** How do you find the next tool like that in your own system before it bites? — Inventory every operation that removes capacity or deletes data, and require for each a floor, a rate limit, a dry run and a two-person rule for large blast radius; then test the restart paths of each subsystem on a schedule, because recovery that has not been exercised is a guess.

    </details>
23. [Principal] How does Conway's law show up in a design interview?
    <details><summary>Answer</summary>

    When you split services, say who owns each and who is on call; a service owned by three
    teams accumulates conflicting assumptions. Shaping teams to the target architecture (inverse
    Conway) is a staff+ point.

    **Follow-up:** The ideal service boundary cuts across two existing teams that will not reorganise. What do you design? — A boundary that matches the teams today with an explicit contract between them (an API or event schema with versioning and a shared SLO), and the target boundary written down as a migration step tied to a trigger, so the architecture does not silently encode a reorg nobody agreed to.

    </details>
24. [Principal] The database hits its ceiling in 18 months. Plan it as a principal.
    <details><summary>Answer</summary>

    Date the ceiling with a forecast; buy time with cheap fixes (indexes, queries, replicas,
    cache); start the long pole (shard-aware application code) now; logical sharding behind a
    flag; physical move last; ADR with triggers; a migration risk register.

    **Follow-up:** Leadership asks why not just buy a distributed SQL database instead. Answer. — It moves the work rather than removing it: queries, transactions and schemas still need to become partition-aware to perform, plus a migration of the data and a new operational skill set. Compare both plans on time to safety margin, people, cost and reversibility; pick the one whose risky step is smallest and latest.

    </details>
25. [Principal] "What would you do with a team of five instead of fifty?"
    <details><summary>Answer</summary>

    Fewer moving parts: a modular monolith on managed services, one database plus replicas, buy
    queues and search, one region with good backups. Keep the one-way doors (data model, IDs,
    API contracts) right and module boundaries clean so splitting later is a two-way door.

    **Follow-up:** Two years later the team is fifty and deploys block each other. What do you split first? — The module with the most deploy contention and the cleanest data boundary (measured, not guessed: deploy queue time and change coupling), behind its existing module interface; split one, run it for a quarter, then decide on the next.

    </details>
26. [Staff] In a past-project deep dive, how do you quantify impact when several changes shipped at once?
    <details><summary>Answer</summary>

    Give the baseline, the after value and the window; attribute what you can (a flag-gated
    rollout or a canary gives a clean A/B; otherwise compare cohorts or time windows) and say
    plainly what share belongs to other changes. Convert to money or people-time where possible
    (\$/month, pages/week), and state what you could not measure.

    **Follow-up:** The interviewer says "so your project did not really matter?" — Separate effect from attribution: show the evidence that isolates your change (the canary delta, the per-cohort numbers), and then the outcome no metric captures but someone can verify (an incident class that stopped, a migration that became possible), without inflating either.

    </details>

## 21. Exercises

1. **Break the tiers.** In `tiered_cost()` (`cost_model.hpp`), replace
   `std::min(remaining, *t.size_gb)` with `*t.size_gb` (charge every tier in full). Predict which
   checks in `principal_check.cpp` section 1 fail and what the bill for 5 TB becomes; explain why the
   hand-computed 1 PB check is blind to it.
   <details><summary>Observed</summary>

   Two checks fail: "tiered egress == GB-by-GB brute force" (max difference \$5,820) and "tiered
   cost == clamp formulation" (max difference ~\$99,900). At 5 TB the broken function charges the
   whole first 10 TB tier, \$900 instead of \$450. The 1 PB case still passes because 1 PB fills
   every bounded tier completely, where the size of the tier and the smaller of the two agree: test
   cases at tier edges hide this bug; volumes inside a tier expose it.

   </details>
2. **Drop the spares.** In `plan()` (`capacity.hpp`), delete `+ o.spares` from `normal`. Which
   checks fail, and in what fraction of the 2,000 random cases? Why does the zone-loss case
   sometimes still pass?
   <details><summary>Observed</summary>

   Two checks fail: "plan() == smallest fleet by brute force" with 756 of 2,000 cases (38%)
   mismatched, and the average-vs-peak negative control, whose peak-sized fleet (now 27 servers)
   is overloaded 5 of 24 hours. The other 62% still pass because whenever zone loss binds
   (`k_zone > k_headroom`), the spares never reached the answer anyway: the zone-loss term
   already buys more than N+2.

   </details>
3. **Flip the sign.** In `flip_interval()` (`tradeoff_matrix.hpp`), swap the conditions `slope < 0`
   and `slope > 0`. Predict which checks fail and why the tornado check fails too.
   <details><summary>Observed</summary>

   "Closed-form flip points == brute-force weight scan" fails with 224 mismatches in 241
   criteria (the ledger's scale-weight flip becomes `inf` instead of 5.667), and "tornado margins
   agree with flip intervals" fails: the tornado bars are computed by re-scoring, independently of
   `flip_interval()`, so once the interval is wrong the two disagree about whether a ±50% swing
   flips the winner. The broken function even reports intervals with `hi < lo`.

   </details>
4. **Spot instances.** Add a `SPOT` commitment to `cost_model.hpp` with a discount and an
   interruption rate that forces recomputation of lost work. Derive the break-even interruption
   rate and add a check that a simulation matches the formula. Reference model: spot costs a
   fraction $s$ of on-demand; interruptions are Poisson at rate $r$ per hour; work is checkpointed
   every $C$ hours and each interruption costs a restart $R$ plus the segment's lost work. A
   segment then takes $E[T] = (1/r + R)(e^{rC} - 1)$ hours on average. (Why: $C$ hours pass without
   an interruption with probability $e^{-rC}$, so a segment fails $e^{rC} - 1$ times on average
   before it succeeds; add the lost hours and one restart per failure and simplify.) Spot wins
   while $s \cdot E[T] / C < 1$. With $s = 0.3$, $C = 1$ h, $R = 0.1$ h the break-even is
   $r^\ast \approx 1.81$ interruptions per hour. The first-order shortcut says that each
   interruption wastes $C/2 + R$ hours, so a share $1 - r(C/2 + R)$ of the time is useful; setting
   that equal to $s$ gives 1.17. It is far off because it only holds while $rC$ is small, and here
   $rC$ is about 1.8. Success: a seeded simulation matches $E[T]$ within 2% at $r = 0.1, 0.5, 1.0$,
   and a negative control without checkpoints (a 10-hour job, $C = 10$) has $r^\ast \approx 0.20$:
   it loses to on-demand at $r = 0.5$, where the checkpointed job still wins.
5. **Prediction intervals.** Extend `fit_growth()` with bootstrap prediction intervals (resample
   residuals). Check that ~90% of held-out months fall inside the 90% interval on synthetic data.
   Two hints: 90% of a normal distribution lies within 1.645 standard deviations of its mean, and
   the residuals are smaller than the real noise, because 13 fitted numbers have adapted to only 36
   months: multiply them by $\sqrt{36/(36-13)} = 1.25$ first. Success: coverage between 85% and 95%
   over 20 seeds x 12 held-out months of `sample_history()` (5% noise), and a 12-month-ahead
   interval of roughly ±9-11% (±1.645 x 5% = ±8.2% of noise, widened by the uncertainty of the
   fit); the interval must be wider for months 13-24 ahead than for months 1-12 (±10.7% against
   ±10.1% in theory).
6. **Cells.** Add a cell size to `PlanOptions` (fixed-size cells, each with its own N+1). Plot total
   servers vs cell size and report the blast radius (customers per cell) next to the overhead.
   Reference (50k QPS, 1k QPS/server, 60%, cells of $c$ servers, $c - 1$ serving):
   $\lceil 50\text{k} / ((c-1) \times 600) \rceil \times c$ = 105 servers for $c = 5$ (21 cells,
   blast radius ~5%), 100 for $c = 10$ (10 cells, 10%), 100 for $c = 20$ (5 cells, 20%), against
   86 for one pool with N+2. Success: your plot reproduces these, and you state the cell size you
   would pick and what its +16% buys.
7. **Minimum flip.** Add `min_flip_distance(decision)`: the smallest change of the *whole* list of
   weights that changes the winner, measured in L1 norm (add up how much every weight moved, up or
   down). Verify against a grid search on 3-criterion
   decisions. Success: within 0.02 (L1) of a 0.01-step grid search on 100 random 3-criterion
   decisions, and never larger than the smallest single-weight distance from `flip_interval()`
   (moving one weight is one of the directions the minimum ranges over).
8. **Record your mocks.** Add `--record` to `mock_interview.cpp` that appends phase timings and
   scores to `principal/out/mocks.jsonl`, and a `--history` summary of average overrun per phase.
   Success: after 20 synthetic sessions with known timings, `--history` prints exactly the
   hand-computed mean overrun per phase against the 45-minute budgets (5, 4, 6, 10, 15, 5); every
   line of the file parses as JSON; a run without `--record` leaves the file untouched.
9. **LLM serving estimates.** Add an "LLM chat" scenario to `estimation_drill.hpp` with tokens per
   request, tokens/s per GPU and \$ per GPU-hour, and output GPUs and \$ per million tokens
   (compare with [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md)).
   Reference, with interview 24's numbers: 4.6M output tokens/s on average at its planning point
   of ~1,450 output tokens/s per GPU is ~3,200 GPUs before peak headroom; at an assumed
   \$2.50/GPU-hour that is \$2.50 / (1,450 x 3,600 / 10^6) ≈ \$0.48 per million output tokens.
   Success: the drill reproduces these to 1% from the same inputs, and the check recomputes them.
10. **Design: an ADR.** Your team must choose self-hosted Kafka vs a managed service. Use
    `build_vs_buy()` and `tradeoff_matrix.hpp`, and fill in a copy of `templates/adr.md`
    with the flip point and the "revisit when" triggers.
    Success criteria:
    - the monthly \$ of both options is shown with its arithmetic (brokers, storage, cross-AZ,
      people at `ENGINEER_YEAR`). Reference for self-hosted (assumptions: 100 MB/s in, 3
      replicas, 7-day retention, 2 consumer groups): 100 MB/s x 604,800 s x 3 ≈ 181 TB of disk
      (~\$14.5k/month at \$0.08/GB-month); 4 zone crossings per byte (section 10) = 400 MB/s ≈
      1.05 PB/month cross-AZ ≈ \$21k/month; 1-2 FTE ≈ \$21-42k/month. Your total must show which
      of the three dominates and what a same-zone-fetch or managed option changes;
    - the decision matrix names at least one flip point as a sentence ("managed wins unless ...");
    - the door type is stated and justified, with the exit cost of the losing option in \$ or weeks;
    - "revisit when" lists two or more observable triggers (a throughput, a price, a team change);
    - a rollback plan exists if the chosen option fails in the first quarter.
11. **Design: a full mock.** Run `./run principal/mock_interview --minutes 60`, design the
    problem on paper, fill in `templates/interview_scorecard.md`, then turn it into a one-page
    design doc with `templates/design_doc.md` and review it with
    `templates/design_review_checklist.md`.
    Success criteria:
    - no phase overran by more than 3 minutes (the scorecard's time table);
    - estimates are within 2x of the reference doc's section 2, and each one drove a decision;
    - the doc states the dominant monthly \$ line with its arithmetic and its lever;
    - the failure table gives the blast radius of the worst failure and a rollback for the rollout;
    - the scorecard scores at least 3 on every signal, with timestamped evidence.
12. **Design: your own deep dive.** Fill in `templates/project_deep_dive.md` for a project you led
    and run `./run principal/mock_interview --deep-dive` with a peer playing the interviewer.
    Success criteria:
    - every phase finished within its budget (45 minutes in total);
    - at least two rejected alternatives with numbers, and who disagreed and how it was resolved;
    - impact stated as baseline → after, with the window and an attribution caveat;
    - one specific production failure with detection, impact and the fix;
    - the peer could say, without asking, which decisions were yours.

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
