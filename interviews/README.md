# Interviews: the method, the cheat sheets and 43 problems at principal depth

This folder is where everything you built turns into 45 minutes of visible reasoning: 43 full
design docs (estimates, APIs, data model, diagrams, deep dives, failures, cost, a
senior/staff/principal table, follow-ups with answers) and this page, the method. The judgement
behind the method (what is graded and why, the trade-off sentence, deciding under uncertainty,
cost and capacity models) lives in [`../principal/`](../principal/README.md); this page is the
practical companion you keep open while you practise.

> **Prerequisite:** the modules in learning order (see the [root README](../README.md)'s 24-week
> plan, which schedules every problem after its core modules). In **Week 0** of that plan, read
> sections 1–5 of this page and [`../principal/`](../principal/README.md) sections 1–7 and 10; read
> principal sections 8–9 (the worked interview, the three levels) before your first timed mock
> (the plan puts them in week 8, the week before it).
> **Used by:** every mock you run with [`../principal/mock_interview.hpp`](../principal/mock_interview.hpp).

## Files

| File | What it is |
|---|---|
| `README.md` | This page: the method, cheat sheets, problem index, patterns, red flags, mocks, schedule. |
| [`_template.md`](_template.md) | The blank 16-section skeleton (sections 0–15) every reference doc follows. Copy it for each blank-page attempt. |
| `01-url-shortener.md` … `43-cluster-scheduler.md` | The 43 reference designs, indexed in [section 7](#7-the-43-problems). |
| [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md) | The 7-signal scorecard you fill in after every mock. |
| [`../principal/mock_interview.hpp`](../principal/mock_interview.hpp) | Picks a problem, runs the phase clock, prints probes and follow-ups, maps your scores to a level. |
| [`../principal/estimation_drill.hpp`](../principal/estimation_drill.hpp) | Seeded estimation problems with a grader (2x on target, 10x right order of magnitude). |

### Suggested order

1. **Week 0** of the root README's 24-week plan: read sections 1–5 (how to practise, the
   framework, what is graded, how loops differ, the estimation cheat sheet) and
   [`../principal/`](../principal/README.md) sections 1–7 and 10 (~5 hours).
2. Learn the section 5 cheat sheet until you can rewrite it from memory; drill with
   `./run principal/estimation_drill --seed 11 --quiz`.
3. When the plan reaches problem 01 (week 7), do it from a blank page with
   [`_template.md`](_template.md), 45 minutes, timer on. Then read
   [`01-url-shortener.md`](01-url-shortener.md) and grade yourself (section 1).
4. Read sections 6–8 (building blocks, problem index, patterns); return to them whenever a
   reference doc surprises you.
5. Read sections 9–10 (communication, red flags) before your first *recorded* mock (week 9),
   then follow section 11 (mock protocol and cadence) and, after the 24 weeks, section 12 (the
   seven-week timed second pass).

---

## 1. How to use this folder

**The problem.** Reading 43 good designs feels like progress and produces almost none. Interviews
test *retrieval under time pressure while talking*: whether you can produce the right question,
number and trade-off at minute 12 with someone watching. Reading trains recognition; only
attempts train retrieval. So the rule of this folder is: **attempt first, read second, grade
third, redo later.**

```mermaid
flowchart LR
    P["Pick a problem<br/>from section 7"] --> A["Blank-page attempt<br/>45 min, timer, recorded"]
    A --> R["Read the reference doc<br/>section by section"]
    R --> G["Grade yourself<br/>scorecard + level table"]
    G --> L["Log the gaps<br/>one line each"]
    L --> D["Drill the gap<br/>module section or cheat sheet"]
    D --> X["Redo from blank<br/>7-10 days later"]
    X --> G
```

**The attempt (45 minutes, no notes).**

- Copy [`_template.md`](_template.md) (or use paper or a drawing tool, as your real loop will).
  Start a timer and a screen or audio recording.
- Read only the title. Write your clarifying questions, then *answer them yourself* with
  written assumptions: real interviewers often say "you decide".
- Follow the phase budgets in section 2. When a phase runs out, write "ran out at X" and move on.
- Say everything out loud, even alone; the recording is how you find the 40-second silences.

**The comparison (30 minutes).** Open the reference doc and compare section by section:

| Reference section | Compare | Typical gap |
|---|---|---|
| 1. Clarify | Did you find the requirement that shapes the design ("no overselling", "feed may lag 10 s")? | Solving the topic, not a problem |
| 2. Estimates | Within 2x? Did each number drive a decision? | Numbers never used |
| 3–4. API, data model | Same partition key? Idempotent writes? Cursor pagination? | Keys before access patterns |
| 5. High-level design | Can you walk one write and one read through your boxes? | Boxes without data flow |
| 6. Deep dives | Same hard parts? Same options? | Deep-diving the easy part |
| 7–11. Scale, failures, security, SLOs, cost | Any of it before minute 40? | Operability as an afterthought |
| 12. Senior / staff / principal | Which column is your answer in, row by row? | Your real level |
| 13–14. Mistakes, follow-ups | Answer the follow-ups out loud *before* opening them | Shallow mechanisms |

**The grade (15 minutes).** Fill in
[`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md)
with evidence from your recording, run
`./run principal/mock_interview --grade s1,s2,s3,s4,s5,s6,s7` for the level signal, and count
how many principal-only points from the doc's section 12 you landed unprompted. Section 11 of
this page has the full rubric.

**The redo.** Log each gap as one actionable line ("did not size the timeline cache", "said
exactly-once without the dedupe key"). Fix it at its source (the module section or this cheat
sheet), then redo the problem from a blank page 7–10 days later. A problem is *done* when two
consecutive attempts reach your target level and finish on time.

**When not to do it this way.** If you have not yet studied a problem's core modules (listed
first in the "Concepts" line at the top of each doc), a blank-page attempt mostly measures that
gap: read them first, attempt second. Modules named later in that line are used in passing; read
only the sections the doc's "Prerequisite reading" line names. The root README's plan already
schedules every problem this way.

## 2. The framework on one page

The clock below is the one encoded in `mock_interview.PHASES` and argued for in
[`../principal/`](../principal/README.md) section 2 (requirements in section 3, estimation in
section 4, trade-offs in section 5, choosing the deep dive in section 7). Each reference doc's
section 0 applies it to that problem.

| Phase | 45 min | 60 min | What you do | What the interviewer evaluates | Phrases that work |
|---|---|---|---|---|---|
| **Clarify & scope** | 0–5 | 0–7 | Users, top 3–4 features, explicit non-goals, scale, NFRs with numbers, "what is the worst day?" | Scope & requirements; handling ambiguity | "Let me pin down users, the top three features and the numbers that drive the design." "I'll put X out of scope so we can go deep on Y. OK?" |
| **Estimate & SLOs** | 5–9 | 7–12 | QPS avg and peak, storage/year, bandwidth, cache size, machines; latency/availability/durability targets | Whether numbers drive decisions | "Peak is ~174k reads/s against ~7k writes/s: read-heavy 25:1, so precompute and cache." |
| **API & data model** | 9–15 | 12–20 | 3–5 calls that matter (idempotency, pagination), entities, keys, the access-pattern table | Data modelling; correctness instincts | "The access pattern 'latest 50 for user U' decides the partition key: `user_id`, clustered by time." |
| **High-level design** | 15–25 | 20–32 | Boxes and arrows for the core flows; walk one write and one read end to end | Can you build something that works before making it fast? | "Let me walk a write through, then a read, so we know it works before we optimize." |
| **Deep dives** | 25–40 | 32–52 | 2–3 genuinely hard parts: options, numbers, choice, revisit trigger | Depth, trade-offs, drive | "The hard part is X. Options A, B, C. A gives us ... at the cost of ...; I pick A because ...; I'd revisit if ..." |
| **Wrap-up** | 40–45 | 52–60 | Failure modes, SLOs and alerts, cost, what breaks at 10x, migration, next steps | Operability, cost, evolution | "Top risk is ..., first alert is ..., at 10x the first thing to break is ..., and it costs roughly ... a month." |

Three rules make the clock work. **Exit conditions, not durations:** leave a phase when its exit
condition is met (scope agreed; numbers made a decision; access patterns chose the keys; one
write and one read walked end to end). **Keep requirements and numbers visible** in a corner and
point at them when you decide. **Follow the interviewer over the clock:** if they pull you into a
deep dive at minute 8, go, and park the rest in one sentence.

```mermaid
flowchart TD
    S["Prompt"] --> C["Clarify and scope"]
    C --> K1{"Check in:<br/>scope agreed?"}
    K1 -->|"no"| C
    K1 -->|"yes"| E["Estimate and SLOs"]
    E --> A["API and data model"]
    A --> H["High-level design:<br/>walk one write, one read"]
    H --> K2{"Check in:<br/>which deep dive?"}
    K2 -->|"you propose,<br/>they agree or redirect"| D["Deep dive on a hard part"]
    D --> P{"Probe or<br/>what if X fails?"}
    P -->|"detect, contain,<br/>recover, user impact"| D
    P -->|"stuck"| R["Recover: requirement,<br/>simplest version, pattern"]
    R --> D
    D -->|"time check"| W["Wrap-up: failures,<br/>SLOs, cost, 10x"]
```

## 3. What interviewers grade, per level

[`../principal/`](../principal/README.md) section 1 defines the seven signals and the bar per
level; this table translates them into **observable behaviours**: things a note-taking
interviewer could write down with a timestamp. Use it to grade your recordings.

| Signal | Senior: observable | Staff: observable | Principal: observable |
|---|---|---|---|
| **Scope & requirements** | Asks about features and scale; writes a requirement list | Writes NFRs with numbers and a consequence each; cuts scope explicitly and says why | Finds the requirement nobody stated (cost ceiling, residency, an existing system to migrate from, the worst day) and lets it reshape the design |
| **Ambiguity** | Asks the interviewer to decide when unsure | Proposes a default, says it out loud, moves on | Names which assumption the design is most sensitive to and what changes if it is wrong |
| **Trade-offs** | Names two options | Chooses with numbers, the cost of the choice and a failure mode | States the revisit trigger, the reversibility of the decision, and how it ages over three years |
| **Technical depth** | Correct boxes; knows what each component does | Goes two levels into the hard part: the key, the protocol, the race, the number | Same depth as staff, plus knows where the depth is *not* worth spending and says so |
| **Communication** | Clear when asked | Signposts phases, checks in at boundaries, draws and talks in sync | Makes the interviewer's job easy: a structured board a third person could read cold |
| **Drive** | Follows the interviewer's lead | Runs the clock; proposes the deep dive and justifies it | Runs the clock *and* re-prioritizes when the interviewer's interest shifts, without losing the thread |
| **Operability & cost** | Mentions replicas and monitoring when asked | SLOs, burn-rate alerts, failure table, monthly \$ by line item, unprompted | Blast radius by design (cells, staged rollout), cost per business unit, who owns and operates it |

**What is not graded** (but candidates over-invest in): the brand of database you pick (the
property you need is graded), exact configuration values, a complete API, drawing polish, and
covering every feature. "What would you cut?" is a better question to have an answer for than
"what else could you add?".

**What changes at staff+ loops.** Commonly: more design rounds, sometimes a deep dive on a system
you built, staff or principal interviewers, and more weight on judgement (scope, trade-offs, org,
migration). The depth bar does not drop; it is assumed.

## 4. How loops differ across company types

Formats change, vary by team and level, and are not fully public. What follows is the commonly
reported, publicly described shape of each type of loop, not a specification. **Ask your
recruiter** (questions at the end of this section); they usually tell you more than any forum.

| Company type | What the design round commonly emphasises | How to adapt | Over-practise |
|---|---|---|---|
| **Large consumer product** (e.g. Meta) | Meta's candidate materials have commonly described two flavours: *system design* (distributed infrastructure) and *product architecture* (a user-facing product: APIs, data model, client-server interaction, pagination, real-time updates). | Ask which one you have. For product architecture, spend more time on API shape, data model and client concerns (offline, sync, perceived latency), less on storage internals. | 05, 06, 13, 20, 21, 27, 29, 30, 40 |
| **Generalist infra-at-scale** (e.g. Google) | Distributed-systems fundamentals and reasoning from numbers; written feedback is commonly reviewed by a hiring committee rather than decided by the interviewer alone. | Over-communicate the reasoning, since it is what gets written down; quantify everything; expect "and at 100x?". | 03, 08, 09, 16, 22, 25, 41, 42, 43 |
| **Leadership-principles culture** (e.g. Amazon) | Amazon publicly states its Leadership Principles are assessed throughout the loop, technical rounds included, and loops include a "Bar Raiser". Design rounds often carry behavioural follow-ups. | Prepare 2–3 stories that pair with design topics (a scaling decision, an outage you owned, a decision you reversed); tie choices to what the customer sees. | 02, 07, 14, 17, 19, 26, 42 |
| **Enterprise and cloud platforms** (e.g. Microsoft) | Varies strongly by org; commonly a design round for senior roles, often a final conversation with a senior leader. Platform teams care about tenancy, reliability, compatibility. | Ask about the team; bring tenancy, isolation and backward compatibility in unprompted. | 02, 16, 19, 24, 28, 32, 36, 43 |
| **Streaming and media** (e.g. Netflix) | Commonly team-specific loops with heavy discussion of systems you have built and of the company's published culture. | Go deep on your own past systems, with numbers and the decisions you would now reverse. | 10, 16, 25, 27, 29, 30 |
| **Marketplaces and logistics** (e.g. Uber, Lyft, DoorDash) | Real-time geo, matching, state that changes every few seconds, pricing pipelines. | Bring update-rate math (pings/s), geo indexing, how to avoid double assignment. | 12, 13, 14, 18, 19, 38, 41 |
| **Payments and fintech** (e.g. Stripe) | Correct money movement: idempotency, ledgers, reconciliation, developer-facing APIs; practical, hands-on rounds are commonly reported alongside design. | Treat every write as retried; explain idempotency keys, double-entry and reconciliation as mechanisms, not words. | 01, 02, 17, 23, 26, 38 |
| **Data and infra platforms** (e.g. Databricks, Confluent) | Internals: storage engines, replication, consensus, distributed query and streaming, control vs data plane, multi-tenancy. | Expect "how does the log actually replicate?"; know the mechanism modules cold. | 03, 15, 16, 18, 19, 28, 34, 35, 42 |
| **AI labs and GPU-heavy products** | Inference serving (batching, KV-cache memory, GPU scheduling, token streaming, per-tenant limits, cost per token), plus data and evaluation pipelines. | Estimate in tokens/s, GPU memory and \$ per GPU-hour; design admission control around the scarce GPU. | 02, 07, 24, 28, 31, 33, 39 |

**Questions to ask the recruiter**, all fair and commonly answered: How many design rounds, and
how long? Is it "system design" or "product/API design"? What tool (whiteboard, a shared doc, a
drawing tool)? Is there a past-project deep dive (if so, prepare two or three projects with
[`../principal/templates/project_deep_dive.md`](../principal/templates/project_deep_dive.md))?
Which level is the loop calibrated for? Will
behavioural questions appear inside design rounds?

## 5. Estimation cheat sheet

Derivations, the recipe and worked examples are in [`../estimation/`](../estimation/README.md)
(sections 2–4, 10 and 12). These are the numbers to carry in your head. Everything here is a
**rough order of magnitude** for planning; real hardware, software and request mixes move them by
2–10x, so say "roughly" and sanity-check against a second anchor.

### 5.1 Powers of two, units and time

| Power | ≈ | Name | Something that size |
|---|---|---|---|
| $2^{10}$ | $10^3$ | KiB ≈ KB | a short JSON document |
| $2^{20}$ | $10^6$ | MiB ≈ MB | a photo |
| $2^{30}$ | $10^9$ | GiB ≈ GB | an hour of HD video |
| $2^{40}$ | $10^{12}$ | TiB ≈ TB | one large HDD |
| $2^{50}$ | $10^{15}$ | PiB ≈ PB | a large data warehouse |
| $2^{60}$ | $10^{18}$ | EiB ≈ EB | a hyperscale object store |

| Period | Seconds | Head value | Requests/period → per second |
|---|---|---|---|
| Day | 86,400 | $\approx 10^5$ (16% high) | 1 M/day ≈ 12/s; 100 M/day ≈ 1,160/s; 1 B/day ≈ 11,600/s |
| 30-day month | 2,592,000 | $\approx 2.6 \times 10^6$ | 1 B/month ≈ 390/s |
| Year | 31,536,000 | $\approx 3 \times 10^7$ (5% low) | 1 B/year ≈ 32/s |

Sizes: int64 or timestamp 8 B; UUID 16 B (36 characters as text); IPv4 4 B, IPv6 16 B; a short
post with metadata a few hundred bytes; a photo 100 KB to a few MB; an hour of video at 5 Mb/s
2.25 GB. **Bits vs bytes:** networks are quoted in bits per second; multiply bytes by 8.
1 PB/day of egress ≈ 93 Gb/s average.

```math
\text{avg QPS} = \frac{\text{DAU} \times \text{actions/user/day}}{86{,}400}, \qquad
\text{peak} \approx 2\text{-}3 \times \text{avg}
```

```math
n = \left\lceil \frac{\text{peak}}{\text{per-server QPS} \times \text{utilization}} \right\rceil, \qquad
\text{servers} = z \left\lceil \frac{n}{z-1} \right\rceil + 2
```

$n$ servers carry the peak. If one of $z$ zones is lost, the other $z - 1$ must still hold $n$ (about 1.5x
for three zones), and N+2 adds two spares: $n$ = 7 gives 3 × ⌈7/2⌉ + 2 = 14
(details and the brute-force check in [`../estimation/`](../estimation/README.md) section 12).
**Little's law** $L = \lambda W$: in-flight requests = arrival rate × time in system (2,000 req/s
at 50 ms needs ~100 concurrent slots). **Utilization:** when a server can finish $\mu$ requests per second
and $\lambda$ arrive, the mean time in an M/M/1 queue (one server, random arrivals), waiting included,
is $1/(\mu - \lambda)$. That is $1/(1 - \rho)$ service times, with utilization $\rho = \lambda/\mu$: 2x at 50%,
5x at 80%, 10x at 90% and 100x at 99%, so plan latency-sensitive tiers at 50–70%.

### 5.2 Latency numbers

The classic table (Dean and Norvig, circulated around 2010) with rough 2020s updates, as printed
by `./run estimation/estimate`:

| Operation | Classic | 2020s rough |
|---|---|---|
| L1 cache reference | 0.5 ns | ~1 ns |
| Main memory reference | 100 ns | ~100 ns |
| Compress 1 KB (Snappy-class) | 3 µs | |
| Send 1 KB over the network | 10 µs at 1 Gb/s | ~80 ns at 100 Gb/s (serialization only) |
| Read 4 KB randomly from SSD | 150 µs | ~80 µs (NVMe) |
| Read 1 MB sequentially from memory | 250 µs | ~50 µs |
| Round trip within a datacenter | 500 µs | 100–500 µs in a zone, ~1 ms across zones |
| Read 1 MB sequentially from SSD | 1 ms | a few hundred µs (NVMe) |
| Disk seek | 10 ms | ~10 ms |
| Read 1 MB sequentially from HDD | 20 ms | ~5–10 ms |
| Round trip California ↔ Netherlands | 150 ms | ~140–150 ms measured RTT; the fiber floor is ~90 ms RTT (~45 ms one way) |

Light in fiber covers ~200 km/ms, so over $d$ km the round-trip floor is $2d / 200$ ms (there and back, km ÷
km per ms): San Francisco ↔
Amsterdam (~8,800 km great circle) ≥ ~88 ms, New York ↔ London (~5,570 km) ≥ 56 ms, typically
70–80 ms measured; real routes are longer than great circles and add queuing, which is why
measured RTTs sit roughly 1.3–1.7x above the floor. Quote RTT or one-way explicitly: a synchronous
cross-region write pays at least one full RTT.

### 5.3 Per-machine capacities (rough orders of magnitude)

Use these to sanity-check, never to replace a load test. "Per node" means one reasonably large
current server or cloud instance, simple requests, healthy hit ratios.

| Component | Rough capacity | Usual limit |
|---|---|---|
| Stateless web/API server | 10³–10⁴ req/s with real logic; ~10⁵ for trivial handlers | CPU, downstream calls (repo examples: ~2k/s for a feed service doing ranking and hydration in [05](05-news-feed.md); ~20k/s for a cache-hit redirect in [01](01-url-shortener.md)) |
| L7 proxy instance | 10⁴–10⁵ req/s | CPU, TLS handshakes |
| Redis, one shard | ~10⁵ simple ops/s; ~10⁶ pipelined | Single-threaded command execution |
| Memcached, one box | 10⁵–10⁶ ops/s | NIC, packets per second |
| Postgres/MySQL primary, large box | Point reads 10⁴–10⁵/s; writes ~10³–10⁴ tx/s | WAL fsync, locks, connections (use a pooler) |
| Wide-column node (Cassandra-like) | ~10⁴–10⁵ writes/s | Compaction, disk |
| Kafka broker | ~100 MB/s ingress (safe planning figure) | NIC, disk; RF 3 triples bytes moved |
| ZooKeeper / etcd ensemble | ~10³–10⁴ writes/s *total*; etcd default quota 2 GB | Consensus round trip; metadata only |
| NVMe SSD | 10⁵–10⁶ random 4 KB IOPS; 2–7 GB/s sequential | Queue depth |
| SATA SSD / HDD | ~10⁴–10⁵ IOPS, ~0.5 GB/s / ~100–200 IOPS, 100–250 MB/s | Interface / seeks |
| Cloud block volume | e.g. AWS gp3 baseline 3,000 IOPS, 125 MB/s | Provisioned limits |
| NIC | 10–100 Gb/s = 1.25–12.5 GB/s | Often the real limit for caches and brokers |
| WebSocket connections | ~10⁵ per server conservative; 10⁶+ tuned (WhatsApp reported over 2 million on one server in 2012) | Memory per connection, heartbeats |
| Object store (S3) | 3,500 writes/s and 5,500 reads/s per prefix (AWS documented) | Key naming; tens of ms per request |
| DynamoDB partition | 1,000 WCU, 3,000 RCU, ~10 GB (AWS documented) | Hot partition keys |
| GPU (H100-class) | 80 GB HBM at ~3 TB/s | Decode is bandwidth-bound: each step reads all weights; batching amortizes it |

### 5.4 Availability, durability and cost anchors

| Availability | Downtime / year | / 30-day month | / day |
|---|---|---|---|
| 99% | 3.65 days | 7.2 h | 14.4 min |
| 99.9% | 8.76 h | 43.2 min | 1.44 min |
| 99.95% | 4.38 h | 21.6 min | 43.2 s |
| 99.99% | 52.6 min | 4.32 min | 8.6 s |
| 99.999% | 5.26 min | 25.9 s | 0.86 s |

Serial dependencies multiply: 999 of 1,000 requests pass each of three 99.9% services, so about 997 pass all
three ($0.999^3 \approx 0.997$). Redundant replicas fail only when all of them are down: two of 99% give
$1 - 0.01^2$ = 99.99%, but only if their
failures are independent ([`../estimation/`](../estimation/README.md) section 10). Availability
is not durability: "11 nines" is a durability *design target* for object storage, about losing
data, not about being reachable ([`../blob_storage/`](../blob_storage/)).

Cost anchors (approximate 2024 us-east-1 list prices from
[`../principal/cost_model.hpp`](../principal/cost_model.hpp); re-check before relying on them).
These are the **canonical prices** for the reference docs: each doc either uses them or states its
own assumption next to its cost table.

| Item | Canonical price | Note |
|---|---|---|
| General-purpose VM, 4 vCPU / 16 GiB | ~\$0.19/hour on demand, **\~\$140/month** | 1-year commitment ~0.62x, 3-year ~0.40x (`COMMITMENT_FACTOR`) |
| Cache RAM | **~\$10 per GB-month** all-in | Managed nodes list at ~\$10–12 per GiB-month (e.g. a 26 GiB `cache.r7g.xlarge` at ~\$0.35–0.44/hour); self-run memory-optimized VMs are ~\$6/GB raw, before replicas and headroom. The [`../caching/`](../caching/) cost model uses \$10 |
| Object storage | ~\$0.023/GB-month | Infrequent access is ~half that; archive tiers roughly 6–20x cheaper, with retrieval fees and delays |
| Internet egress | ~\$0.09/GB for the first 10 TB/month, falling to ~\$0.05/GB above 150 TB | Tiered like a tax bracket; CDN commits at PB scale go far lower |
| Cross-AZ transfer | ~\$0.02/GB (\$0.01 each way) | Replication and consumers cross zones by default |

At scale, **egress and cross-AZ traffic are the usual surprise**, not servers.

## 6. Building blocks menu

The components you will draw in almost every design, with the number that says whether it fits,
the failure mode to mention before you are asked, and the module that builds it. A box without
its failure mode is a staff+ red flag (section 10).

| Block | Reach for it when | One number | Failure mode to mention | Module |
|---|---|---|---|---|
| **DNS / global LB** | Routing users to a region; regional failover | TTL: seconds to minutes (resolvers may cache longer) | Stale records slow failover | [`networking`](../networking/) |
| **CDN** | Cacheable content, video segments, images, global users | Origin load = (1 − hit ratio) × requests: 95% → 99% cuts origin 5x (5 misses per 100 become 1) | Cache-key bugs leaking private data; purge stampeding the origin | [`networking`](../networking/), [`caching`](../caching/) |
| **Load balancer** (L4 / L7 gateway) | Spreading load; L7 adds routing, TLS, auth, rate limits | L7: 10⁴–10⁵ req/s per instance | Shared blast radius; gateway retries amplify overload; long-lived connections skew L4 balance | [`networking`](../networking/), [`api_design`](../api_design/) |
| **In-process cache** | Hottest keys and config, sub-µs reads | ~100 ns vs ~200 µs over the network | N copies go stale independently | [`caching`](../caching/) |
| **Distributed cache** (Redis/Memcached) | Read-heavy data, hot objects, sessions | ~10⁵ ops/s per Redis shard | Stampede on expiry, stale-set races, hot keys, cold start | [`caching`](../caching/) |
| **Relational DB** | Transactions, constraints, ad-hoc queries: the default until a number says otherwise | One primary: ~10³–10⁴ writes/s | Async failover loses acked writes; replica lag; connection exhaustion | [`databases`](../databases/), [`replication`](../replication/) |
| **Distributed SQL** (Spanner/CockroachDB-like) | Relational semantics beyond one machine or region | Commit ≥ RTT to a majority | Cross-region latency on every write; hot ranges | [`consensus`](../consensus/) |
| **Key-value / wide-column** (DynamoDB/Cassandra/Bigtable) | Access by known key at huge scale and write rate | DynamoDB: 1,000 WCU per partition | Hot partitions; limited cross-key transactions; tombstones | [`partitioning`](../partitioning/), [`storage_engines`](../storage_engines/) |
| **Object store** | Media, files, backups, artifacts | ~\$0.023/GB-month; 3,500 PUT/s per prefix | Tens of ms per request; small-file overhead; lifecycle rules deleting data | [`blob_storage`](../blob_storage/) |
| **Message queue** (SQS/RabbitMQ-like) | Work distribution, retries, load leveling | Visibility timeout vs processing time | Poison messages, duplicate redelivery, unbounded backlog | [`messaging`](../messaging/) |
| **Distributed log** (Kafka-like) | Ordered, replayable streams, many consumers, CDC | ~100 MB/s per broker; order only per partition | Consumer lag, rebalance pauses, hot partitions, loss with `acks=1` | [`messaging`](../messaging/) |
| **Stream processor** (Flink-like) | Windows, joins, real-time counters | Watermark = "every event up to this time has probably arrived"; waiting longer is more complete but later | Late events, state growth, slow restore | [`stream_processing`](../stream_processing/) |
| **Batch / warehouse** | Reconciliation, analytics, backfills | Hours of latency, huge scan throughput | Skewed joins, stragglers | [`stream_processing`](../stream_processing/) |
| **Search index** (Lucene-like) | Full text, relevance, facets | Refresh ~1 s (near-real-time) | Index lags the source of truth; scatter-gather tail | [`search_geo`](../search_geo/) |
| **Geo index** (geohash/quadtree/S2/H3) | "Nearby", moving objects | Cell size vs radius; drivers × pings/s | Boundary misses (query neighbors); dense hot cells | [`search_geo`](../search_geo/) |
| **Time-series DB** | Metrics | ~1–2 bytes/point with Gorilla-style compression | Cardinality explosion from unbounded labels | [`observability`](../observability/) |
| **Coordination service** (ZooKeeper/etcd) | Leader election, locks, membership, small config | 10³–10⁴ writes/s total; GBs, not TBs | Used as a database; locks without fencing tokens | [`consensus`](../consensus/) |
| **Workflow engine** (Temporal-like) | Multi-step processes with retries and compensations | History size per workflow | Non-deterministic workflow code; compensations that fail | [`architecture`](../architecture/) |
| **Rate limiter** | Protection, quotas, fairness | Token bucket: rate + burst | Fail open vs closed when its store is down | [`reliability`](../reliability/) |
| **Sketches** (HLL, count-min, Bloom) | Unique counts, heavy hitters, dedupe at huge scale | HLL: 12 KB for ~0.81% standard error (Redis; about 2 of 3 counts are within it) | Approximation leaking into billing paths | [`probabilistic`](../probabilistic/) |
| **Connection gateway** (WebSocket/SSE) | Chat, presence, live updates, token streaming | ~10⁵–10⁶ connections per server | Reconnect storms after a deploy | [`networking`](../networking/) |

**How to choose storage.** Start from the access pattern and the transaction boundary, not a
brand. A specific requirement (residency, team skills, a managed-service mandate) can override
any branch; saying so is a signal.

```mermaid
flowchart TD
    Q0{"What is the data?"} -->|"blobs over ~1 MB:<br/>media, files, artifacts"| OBJ["Object store<br/>+ metadata row in a DB"]
    Q0 -->|"records"| Q1{"Need multi-row transactions<br/>or ad-hoc queries and joins?"}
    Q1 -->|"yes"| Q2{"Fits one primary?<br/>writes under ~10k/s,<br/>data under a few TB"}
    Q2 -->|"yes"| SQL["Relational DB<br/>primary + replicas"]
    Q2 -->|"no"| Q3{"One shard key keeps<br/>most transactions local?"}
    Q3 -->|"yes"| SH["Sharded relational<br/>Vitess, Citus, app-level"]
    Q3 -->|"no"| NEW["Distributed SQL<br/>Spanner, CockroachDB"]
    Q1 -->|"no"| Q4{"Access by known key<br/>at high write rate?"}
    Q4 -->|"yes"| KV["Key-value or wide-column<br/>DynamoDB, Cassandra, Bigtable"]
    Q4 -->|"no"| Q5{"Dominant query shape?"}
    Q5 -->|"full text, relevance"| SE["Search index<br/>fed by CDC from the source of truth"]
    Q5 -->|"time-stamped metrics"| TS["Time-series DB"]
    Q5 -->|"aggregations over<br/>billions of rows"| OLAP["Columnar warehouse / OLAP"]
    Q5 -->|"multi-hop relationships"| GR["Graph store, or<br/>adjacency lists in KV"]
    Q5 -->|"hot reads, rebuildable"| CA["Cache in front of<br/>the source of truth"]
```

The flowchart hides two things: **most real systems use several stores** (one source of truth,
derived stores fed by CDC or an outbox, see [`../messaging/`](../messaging/)), and **"fits one
primary" deserves a number every time**: a well-sized relational primary carries more than most
prompts need and is far simpler to operate.

## 7. The 43 problems

Difficulty: ★☆☆ warm-up, one hard part; ★★☆ two or three hard parts, standard senior material;
★★★ several interacting hard parts where staff+ depth shows. "Often asked at" is where the themes
match the company's products and commonly reported experiences; any problem can appear anywhere.

| # | Problem | ★ | Often asked at | Core concepts | The one hard thing |
|---|---|---|---|---|---|
| 01 | [URL shortener](01-url-shortener.md) | ★☆☆ | Generalist, fintech | estimation, api_design, partitioning, caching | Unique short IDs without a coordination bottleneck; a 100:1 read path served from cache |
| 02 | [Rate limiter](02-rate-limiter.md) | ★★☆ | Generalist, fintech, platforms, AI labs | reliability, caching, consensus | A global limit across many nodes without a synchronous central hop per request; fail open or closed |
| 03 | [Key-value store](03-key-value-store.md) | ★★★ | Infra, data platforms | partitioning, replication, storage_engines | Tunable N/R/W consistency under concurrent writes and failures: vector clocks, hinted handoff, anti-entropy |
| 04 | [Unique ID generator](04-unique-id-generator.md) | ★☆☆ | Generalist, infra | partitioning, replication | Time-ordered IDs with no per-ID coordination that survive clocks going backwards |
| 05 | [News feed](05-news-feed.md) | ★★★ | Consumer product | caching, messaging, partitioning | Fan-out on write vs read, and the celebrities that break either |
| 06 | [Chat system](06-chat-system.md) | ★★★ | Consumer product, enterprise | networking, messaging, databases | Per-conversation order and reliable delivery to offline, multi-device users over stateful connections |
| 07 | [Notification system](07-notification-system.md) | ★★☆ | Consumer product, platforms | messaging, reliability | At-least-once through flaky third-party providers without duplicate spam |
| 08 | [Typeahead](08-typeahead.md) | ★★☆ | Generalist, consumer product | search_geo, caching, stream_processing | Fresh top-k per prefix within a per-keystroke budget of tens of ms |
| 09 | [Web crawler](09-web-crawler.md) | ★★★ | Generalist, search, AI labs | messaging, probabilistic, blob_storage | A frontier that is polite per host, prioritised and deduplicated across billions of URLs |
| 10 | [Video streaming](10-video-streaming.md) | ★★★ | Media, consumer product | blob_storage, networking, messaging | The transcoding pipeline plus CDN economics: egress dominates the bill |
| 11 | [File sync](11-file-sync.md) | ★★★ | Consumer product, enterprise | blob_storage, databases, messaging | Chunk-level dedup and delta sync with conflicts from devices that edit offline |
| 12 | [Ride hailing](12-ride-hailing.md) | ★★★ | Marketplaces | search_geo, stream_processing, consensus | A geo index under constant location updates, and matching that never assigns a driver twice |
| 13 | [Proximity service](13-proximity-service.md) | ★★☆ | Marketplaces, consumer product | search_geo, caching, databases | Choosing the geo index and handling cell boundaries and dense cities |
| 14 | [Ticket booking](14-ticket-booking.md) | ★★★ | Marketplaces, e-commerce | databases, reliability, caching | No overselling under flash-sale contention: holds with expiry, a waiting room, admission control |
| 15 | [Distributed message queue](15-distributed-message-queue.md) | ★★★ | Infra, data platforms | messaging, replication, storage_engines | A replicated partitioned log: ISR, `acks=all`, high watermark, consumer-group rebalancing |
| 16 | [Metrics and monitoring](16-metrics-monitoring.md) | ★★★ | Infra, platforms | observability, storage_engines, stream_processing | Ingestion with cardinality control, compressed time series, alerting that works while things fail |
| 17 | [Payment system](17-payment-system.md) | ★★★ | Fintech, e-commerce | api_design, databases, architecture | Exactly-once money movement over unreliable providers: idempotency, double-entry ledger, reconciliation |
| 18 | [Ad click aggregator](18-ad-click-aggregator.md) | ★★★ | Ads, data platforms | stream_processing, probabilistic, messaging | Exactly-once counts in event-time windows with late and duplicate events |
| 19 | [Job scheduler](19-job-scheduler.md) | ★★★ | Infra, platforms | consensus, messaging, reliability | Safe execution when workers die mid-run: leases and fencing tokens |
| 20 | [Collaborative editor](20-collaborative-editor.md) | ★★★ | Productivity, consumer product | replication, networking | Converging concurrent edits (OT vs CRDT) with local-first latency |
| 21 | [Leaderboard](21-leaderboard.md) | ★★☆ | Gaming, consumer product | caching, partitioning, databases | "What is my rank?" when one sorted set no longer fits one node |
| 22 | [Search engine](22-search-engine.md) | ★★★ | Generalist, search | search_geo, partitioning, stream_processing | Index freshness vs query latency; the scatter-gather tail |
| 23 | [Stock exchange](23-stock-exchange.md) | ★★★ | Fintech, trading | consensus, messaging, architecture | Deterministic, totally ordered matching at microsecond latency that survives failures |
| 24 | [LLM serving platform](24-llm-serving-platform.md) | ★★★ | AI labs, cloud platforms | reliability, networking, caching, observability | GPU utilization vs latency: continuous batching, KV-cache memory, per-tenant admission |
| 25 | [Distributed cache](25-distributed-cache.md) | ★★☆ | Infra, generalist | caching, partitioning, replication | Hot keys and rebalancing without stampedes; a stated consistency bound |
| 26 | [Hotel reservation](26-hotel-reservation.md) | ★★★ | Marketplaces, e-commerce | databases, consensus, api_design | Inventory per (hotel, room type, night) without double booking; a deliberate overbooking policy |
| 27 | [Instagram](27-instagram.md) | ★★★ | Consumer product | blob_storage, networking, caching | Media pipeline and storage tiers plus feed generation, priced end to end |
| 28 | [CI/CD platform](28-ci-cd-platform.md) | ★★★ | Platforms, infra, AI labs | messaging, architecture, blob_storage | Multi-tenant scheduling of untrusted workloads: isolation, fairness, artifact caching, secrets |
| 29 | [Recommendation system](29-recommendation-system.md) | ★★★ | Consumer product, ads, media | search_geo, caching, stream_processing, messaging | Candidate generation → ranking within a latency budget, with features consistent between training and serving |
| 30 | [Experimentation platform](30-experimentation-platform.md) | ★★★ | Consumer product, platforms | observability, stream_processing, messaging | Trustworthy results at scale: deterministic assignment, exposure logging, SRM, peeking and variance reduction |
| 31 | [ML training platform](31-ml-training-platform.md) | ★★★ | AI labs, cloud platforms | reliability, blob_storage, consensus | Keeping thousands of GPUs productive: gang scheduling on the network topology, checkpoints vs failure rate |
| 32 | [Video conferencing](32-video-conferencing.md) | ★★★ | Collaboration, enterprise, consumer | networking, reliability, consensus | Real-time media under 300 ms: SFU fan-out, simulcast layer selection, congestion control, cascading |
| 33 | [Vector search / RAG retrieval](33-vector-search-rag.md) | ★★★ | AI labs, data platforms, search | search_geo, storage_engines, partitioning | ANN recall vs memory vs latency, filtered and hybrid search, and re-embedding without downtime |
| 34 | [Lakehouse data platform](34-lakehouse.md) | ★★★ | Data platforms (e.g. Databricks), cloud | stream_processing, storage_engines, blob_storage | ACID commits on object storage with optimistic concurrency; small files, data skipping and shuffles |
| 35 | [Logging platform](35-logging-platform.md) | ★★★ | Infra, observability vendors, platforms | observability, messaging, search_geo, storage_engines | Indexing cost: full-text vs label-only, tiers and retention, per-tenant isolation at TB/day |
| 36 | [Feature flags and config](36-feature-flags.md) | ★★★ | Platforms, generalist | architecture, reliability, networking | Changing behaviour everywhere in seconds without becoming the outage: bucketing, propagation, last-known-good |
| 37 | [Ad serving](37-ad-serving.md) | ★★★ | Ads (e.g. Google, Meta, Amazon) | search_geo, stream_processing, probabilistic | Retrieve, predict and auction within ~100 ms while pacing budgets and capping frequency across a fleet |
| 38 | [Fraud and risk scoring](38-fraud-detection.md) | ★★★ | Fintech, marketplaces | stream_processing, probabilistic, observability, security | A decision in ~100 ms on point-in-time features, with labels that arrive weeks late and an adversary that adapts |
| 39 | [LLM gateway and agent platform](39-llm-gateway.md) | ★★★ | AI labs, cloud and platform teams | reliability, security, caching, architecture | Routing, fallback and token quotas across providers, plus durable, sandboxed agent runs |
| 40 | [Content moderation](40-content-moderation.md) | ★★★ | Consumer product, social | probabilistic, messaging, observability, security | Hash matching + classifiers + human review, prioritised by expected harm, with appeals and policy versions |
| 41 | [Maps and navigation](41-maps-navigation.md) | ★★★ | Marketplaces, consumer product, cloud | search_geo, stream_processing, networking, caching | Continental routing in milliseconds (contraction hierarchies vs live traffic) and tile serving through a CDN |
| 42 | [Object storage (S3)](42-object-storage.md) | ★★★ | Cloud (e.g. Amazon, Microsoft), infra | blob_storage, partitioning, consensus, storage_engines | Metadata for trillions of objects with strong consistency, erasure-coded data that survives an AZ |
| 43 | [Cluster scheduler](43-cluster-scheduler.md) | ★★★ | Infra, cloud, AI labs | consensus, reliability, architecture | Packing, preemption and fair sharing at thousands of decisions per second, with state in a consensus store |

**If you only have time for eight**, do 01, 02, 05, 06, 14, 15, 17 and 24: between them they
cover read-heavy caching, distributed counters, fan-out, stateful connections, contention,
replicated logs, money-grade correctness and GPU economics. The other thirty-five recombine those
patterns (section 8); 29–43 add the ML, data-platform, trust-and-safety and infrastructure-platform
problems that AI labs, data companies and platform teams ask.

## 8. Patterns that recur across problems

Forty-three problems recombine about two dozen patterns. Learn each once, with its mechanism and
failure mode, and you recognise it in minute three of an unfamiliar prompt.

| Pattern | Mechanism, and its catch | Used in | Module |
|---|---|---|---|
| **Fan-out on write vs read** | Precompute per-user inboxes (fast reads, write amplification) or merge at read (cheap writes, slow reads); hybrid for high-fan-out producers | 05, 06, 07, 27 | [`caching`](../caching/), [`messaging`](../messaging/) |
| **Hot keys and celebrities** | Local L1 caches, key replication, salted/split writes, request coalescing; the catch is merging the pieces | 01, 05, 13, 14, 21, 25, 27 | [`partitioning`](../partitioning/) |
| **Idempotency keys** | Idempotent = doing it twice has the effect of doing it once ("set to 5" is, "add 1" is not). Store key → result; replay duplicates; reject the same key with a different payload; TTL | 01, 07, 14, 17, 26 | [`api_design`](../api_design/) |
| **Exactly-once effects** | At-least-once delivery + idempotent consumer (dedupe table, upserts, transactional offsets); never "exactly-once delivery" | 07, 15, 17, 18, 19, 23, 34 | [`messaging`](../messaging/) |
| **Outbox and CDC** | Event row in the same transaction as the state change; a relay or CDC publishes it (no dual write) | 05, 07, 11, 17, 22, 26 | [`messaging`](../messaging/), [`architecture`](../architecture/) |
| **Geo-indexing** | Geohash/S2/H3 cells or quadtrees sized to the radius; always search neighbor cells | 12, 13, 27, 41 | [`search_geo`](../search_geo/) |
| **Counters at scale** | Sharded counters, local aggregation then flush, CRDT counters; HLL/count-min when approximate is acceptable | 02, 05, 18, 21, 27, 37, 38 | [`probabilistic`](../probabilistic/), [`replication`](../replication/) |
| **Ordered delivery** | Order only where needed (per key, per conversation) with sequence numbers; global order needs a single sequencer | 06, 11, 15, 20, 23 | [`messaging`](../messaging/), [`consensus`](../consensus/) |
| **Read-heavy caching** | Cache-aside + TTL + invalidate on write, CDN for public content; state the staleness bound | 01, 08, 10, 13, 21, 25, 27, 41 | [`caching`](../caching/) |
| **Write-heavy ingestion** | Append-only logs, LSM-trees, batching, partitioned writes, downsampling | 03, 09, 15, 16, 18, 35 | [`storage_engines`](../storage_engines/) |
| **Precompute vs compute on read** | Materialized views, top-k per prefix, precomputed timelines; the catch is freshness and backfills | 05, 08, 21, 22, 29 | [`stream_processing`](../stream_processing/) |
| **Contended inventory** | Conditional updates or row locks, holds with expiry, a waiting room in front of the hot item | 14, 17, 26 | [`databases`](../databases/) |
| **Sagas and workflows** | Orchestrated steps with compensations on a durable workflow engine; every step idempotent | 17, 19, 26, 28 | [`architecture`](../architecture/) |
| **Leases and fencing** | Time-bound leases from a consensus service; storage rejects stale fencing tokens | 03, 04, 06, 15, 19, 23, 28 | [`consensus`](../consensus/) |
| **Consistent hashing** | Ring with virtual nodes, rendezvous or jump hash; ~1/N of keys move on resize | 03, 15, 22, 25, 33, 42 | [`partitioning`](../partitioning/) |
| **Event time and watermarks** | Event-time windows, watermarks, allowed lateness, batch reconciliation for the stragglers | 08, 12, 16, 18, 30 | [`stream_processing`](../stream_processing/) |
| **Connection gateways** | Connection servers + a user → gateway registry + pub/sub; plan for reconnect storms | 06, 12, 20, 24, 32 | [`networking`](../networking/) |
| **Direct-to-blob upload** | Presigned URLs, multipart/resumable uploads, then an event triggers processing | 10, 11, 27, 28 | [`blob_storage`](../blob_storage/) |
| **Admission control** | Token buckets, priority queues, per-tenant quotas; shed early with 429/503; retry budgets | 02, 14, 23, 24, 28, 31, 35, 39, 43 | [`reliability`](../reliability/) |
| **Blast-radius isolation** | Cells, shuffle sharding, per-tenant quotas, staged rollouts | 02, 16, 24, 28, 35, 36 | [`reliability`](../reliability/), [`architecture`](../architecture/) |
| **Deterministic bucketing** | hash(salt, id) → [0, 1), where 0 is possible and 1 is not: stable, stateless assignment; monotone percentage rollouts; a fresh salt per experiment or flag so cohorts are independent | 30, 36, 37 | [`architecture`](../architecture/), [`observability`](../observability/) |
| **ANN retrieval** | Embed, index with HNSW or IVF-PQ, search with a recall budget, filter during traversal, rerank the top candidates exactly | 29, 33 | [`search_geo`](../search_geo/) |
| **Optimistic commits on a log** | Put-if-absent of the next log entry (or compare-and-swap of a pointer); losers re-read, check conflicts, retry | 17, 34, 43 | [`stream_processing`](../stream_processing/), [`consensus`](../consensus/) |
| **Approximate dedupe** | Bloom filter first (no false negatives), exact check behind it where correctness matters | 09, 18, 22, 40 | [`probabilistic`](../probabilistic/) |
| **Control plane vs data plane** | Consensus-backed metadata; the data plane caches it and keeps serving if the control plane is down (static stability) | 03, 15, 24, 25, 28, 32, 36, 42, 43 | [`consensus`](../consensus/), [`reliability`](../reliability/) |

**How to use the table in an interview.** When you hear the prompt, name the patterns out loud
("this is contended inventory plus a waiting room") and you have chosen your deep dives. When a
follow-up surprises you, ask which pattern it belongs to; the mechanism and failure mode come
with it.

## 9. Communication techniques

Communication is how the interviewer *sees* your judgement. These techniques are mechanical;
practise them until they are habits.

**Driving.** Announce the plan in the first minute ("clarify, estimate, API and data model,
high-level design, then the two hardest parts, then failures and cost"). At each boundary say
where you are and what is next. If the interviewer redirects, follow and re-plan out loud.

**Signposting.** Number and name things before explaining them: "Three requirements drive this
design: ...", "Two options for the ID; let me compare them on three axes." Signposts let the
interviewer take notes and let you recover your place.

**Checking in.** At phase boundaries, with a proposed default: "Does this scope match what you
had in mind?", "I'd like to go deep on X first; or is there a part you'd prefer?". Never an
open "what should I do?". Silence longer than ~20 seconds loses the interviewer: narrate what
you are checking ("does the cache fit: 500M users × 800 entries × 16 bytes ..."), not keystrokes.

**Whiteboarding diagrams.**

- Layout: requirements and numbers in a top-left box you never erase; clients left, storage
  right; a column for decisions and parked questions ("parked: ranking; decided: cursors").
- Label boxes with role *and* key property ("Timeline cache: user_id → 800 entries, ~12.8 TB for 2 copies"),
  not just a brand. Show which boxes hold state and which is the source of truth.
- Number the write path's arrows (1, 2, 3 ...), letter the read path's, and walk them in order.
- In a shared document, keep an outline with [`_template.md`](_template.md)'s sections and
  small ASCII diagrams.

**Handling "what if X fails?"** Answer in four parts, every time:

1. **Detect:** how you know (health checks, timeouts, a metric and its alert).
2. **Contain:** the blast radius (which users, which features) and what limits it.
3. **Recover:** the mechanism (failover, idempotent retry with backoff, replay from the log,
   cache rebuild) and how long it takes.
4. **User impact:** what the user sees, what data can be lost (RPO), how long it degrades (RTO).

Then ask whether it is **slow rather than dead**: a slow dependency is often more dangerous than
a dead one (timeouts, piled-up retries, full thread pools), and saying so is a staff signal.

**Handling "why not Y?"** Usually a probe of whether you considered the alternative, not a hint
that you are wrong. Answer with the trade-off sentence ("Y gives A at the cost of B; here B
matters more because C; if D changed I'd switch"). If Y is genuinely better, say so and adopt it.

**Recovering when stuck.** In order:

1. Re-read your requirements box: "which requirement am I serving here?"
2. Solve the simplest version first: one machine, no failures, then add one complication.
3. Make the problem concrete: walk one specific request with specific numbers.
4. Name the pattern (section 8) it resembles and borrow that mechanism.
5. State the gap and propose a direction: "I'm not sure how to make this exactly-once yet; my
   instinct is a dedupe table keyed by event ID. Let me check that against a crash between the
   write and the ack."

**Saying "I don't know" well.** Bluffing is worse than not knowing; the interviewer often knows.
Say what you know, what you would reason from, and how you would find out: "I don't remember the
exact per-partition limit; I'd expect thousands of writes per second from how partitions map to
nodes; I'd check the docs, and design so a hot key can be split if it is lower."

**Taking hints.** A hint is a rescue attempt: "Good point, that breaks my assumption that writes
are uniform. Let me adjust: ..." Never argue with it; never pretend you were about to say it.

**Ending well.** With two minutes left, stop adding and summarise: requirements met, key
decisions and their trade-offs, the top risk, what you would do next.

## 10. Twenty red flags that sink candidates at staff+

[`../principal/`](../principal/README.md) section 16 lists the core eight. This is the extended
list with the fix for each; most candidates show two or three of them, and each is enough to cap
a staff+ score.

| # | Red flag | What the interviewer concludes | The fix |
|---|---|---|---|
| 1 | Drawing a memorized architecture before agreeing on scope | Pattern-matching, not designing | Clarify for ~5 minutes; then say what differs from the textbook version and why |
| 2 | Non-functional requirements without numbers ("fast", "scalable") | Cannot turn needs into a design | Every NFR gets a number and a consequence: "p99 < 200 ms, so no fan-out read at request time" |
| 3 | Estimates that never change a decision | Ritual, not reasoning | End every number with "so ...": "12.8 TB of timelines, so ~130 cache nodes, not thousands" |
| 4 | Technology by brand ("use Kafka") | Knows names, not properties | Name the property first: "an ordered, replayable, partitioned log; Kafka is one" |
| 5 | One consistency word for the whole system | Has not thought about read paths | State consistency per path: "read-your-writes for the author, bounded staleness for followers" |
| 6 | Deep-diving the easy part (the load balancer) and skipping the hard one | Cannot find the crux | Name the hard part explicitly at the transition and justify the choice |
| 7 | "Exactly-once" as a word | Mechanism gap | "At-least-once delivery plus an idempotent consumer keyed by event ID" |
| 8 | Choosing the database before the access patterns | Data modelling by habit | Write the access-pattern table first; let it pick the partition key and the store |
| 9 | Unacknowledged single points of failure | Not thinking in failures | Point at each stateful box: how it fails over, what is lost, how long it takes |
| 10 | "Add replicas" as the answer to every failure | Shallow reliability | Detect, contain, recover, user impact (section 9); slow vs dead |
| 11 | Retries without backoff, jitter, budgets or idempotency | Will cause the next outage | Bounded retries at one layer that wait longer each time (backoff) plus a random part (jitter, so 1,000 clients do not return in the same instant), a retry budget, idempotent endpoints |
| 12 | A cache with no invalidation story or staleness bound | Correctness gap | Say how entries are invalidated, the race you accept, and the bound in seconds |
| 13 | Ignoring skew: hot keys, celebrities, flash sales | Designs for the average | Ask "what is the hottest key?" and size for it explicitly |
| 14 | Over-engineering: active-active multi-region for a modest workload | Poor cost judgement | Size to requirements; name the trigger that would justify the next step |
| 15 | Bluffing a fact or a number | Untrustworthy in design reviews | Say what you know, how you'd reason, how you'd verify (section 9) |
| 16 | Arguing with or ignoring hints | Uncoachable | Acknowledge, adjust out loud, continue |
| 17 | Monologue without check-ins, or waiting to be told what to do | Will not drive a design review | Check in at phase boundaries with a proposed default; propose the deep dive yourself |
| 18 | No cost, ever | Cannot own a budget | One line of \$ arithmetic for the dominant cost and the lever to reduce it |
| 19 | No operability: no SLOs, alerts, deploy or rollback story | Has not been on call for it | Two SLIs with targets, one burn-rate alert, staged rollout with automatic rollback |
| 20 | Greenfield only: no migration, ownership or team story | Not ready to change a real system | "From today's system: dual-write or CDC backfill, verify, cut over, keep a rollback; team X owns Y" |

## 11. Mock interviews and self-grading

Mocks are where you find out what you can produce under pressure. **Cadence** in the root
README's 24-week plan: one solo mock every other week from week 9 (a mock must draw a problem you
studied at least two weeks earlier, and the first full practice problem, 01, is in week 7),
weekly from week 20 (alternating solo and partner mocks), and close to daily in the last two
weeks before a real loop. `mock_interview.hpp --upto-week W` draws only from problems the plan has
scheduled by week W (use the current week minus two); `--studied 01,03,25` draws from a list (with
both, the union), and `--problem N` picks one.

### 11.1 Solo protocol (timer and recording)

1. `./run principal/mock_interview --seed <n>` picks a problem and prints the phase clock
   (`--minutes 60`, `--problem 17`, `--no-pause` to print it all at once). Do not open the
   reference doc. Record your screen and voice; use the medium your real loop uses.
2. Talk the whole time. At each phase boundary, answer the printed probe out loud. Stop at the
   time limit, even mid-sentence.
3. Within 24 hours, watch the recording at 1.5x; fill in the scorecard's time-check table, then
   the seven signals with timestamped evidence. Compare with the reference doc (section 1) and
   schedule the redo.

### 11.2 With a peer

- **Before:** the interviewer reads the reference doc for 20 minutes and prepares answers to
  likely clarifying questions, one probe per phase, one failure injection ("the cache cluster
  just lost a node") and two follow-ups from the doc's section 14.
- **During:** answer questions briefly, say "you decide" at least once, inject the failure during
  the deep dive, and take timestamped notes against the scorecard, not against the reference
  design: the candidate is graded on reasoning, not on matching the doc.
- **After (15 minutes):** the level signal first, then the evidence: strongest moment, biggest
  gap as one actionable sentence, any red flag from section 10. Then swap roles: interviewing
  others is how you learn what the rubric sees.

### 11.3 With an experienced interviewer

Two or three calibration mocks in the last three weeks before your loop. Ask them to grade against your target
level, to name the first moment they would have written something negative, and to push
follow-ups until you break, so you find your depth limit.

### 11.4 The self-grading rubric

**Two scores**, because they measure different things. **The level signal** comes from the seven
signals in
[`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md),
each scored 1–4 (missed or rescued / adequate with prompting / solid unprompted / changed the
framing; the per-signal level-4 anchors are in the scorecard).
`./run principal/mock_interview --grade 3,3,3,3,3,3,3` grants senior or staff when at most
one signal is one point below its bar and the total meets the bar's total (for staff, never
technical depth or drive: `4,2,4,2,4,2,4` is senior, `3,2,3,3,4,3,3` is staff); principal needs 4 on
scope and trade-offs, nothing below 3, and any two other signals at 4 (e.g. `4,3,4,3,4,3,4`).
Staff+ loops often add a past-project deep dive: rehearse it with
[`../principal/templates/project_deep_dive.md`](../principal/templates/project_deep_dive.md) and
`./run principal/mock_interview --deep-dive`.

**The coverage score** compares your attempt with the reference doc. Score each line 0 (missing),
1 (present but shallow or late) or 2 (present, quantified, on time):

| # | Did you ... | Reference section |
|---|---|---|
| 1 | Agree on 3–4 features and explicit non-goals within ~5 minutes? | 1 |
| 2 | Write NFRs with numbers (latency SLO, availability, durability, consistency per path)? | 1 |
| 3 | Estimate peak QPS, storage and the dominant resource within 2x, and use them? | 2 |
| 4 | Define the critical API calls with idempotency and pagination? | 3 |
| 5 | Choose keys and stores from an access-pattern table? | 4 |
| 6 | Walk one write and one read end to end through the diagram? | 5 |
| 7 | Pick the same hard parts as the reference (or better ones, with reasons)? | 6 |
| 8 | Compare options with numbers and state the trade-off sentence? | 6 |
| 9 | Say what breaks at 10x and the fix? | 7 |
| 10 | Cover failures with detect, contain, recover, user impact? | 8 |
| 11 | Mention abuse, privacy or security where the problem invites it? | 9 |
| 12 | Name SLIs, SLOs and at least one alert? | 10 |
| 13 | Estimate the dominant monthly cost and its lever? | 11 |
| 14 | Land at least two principal-only points from the level table? | 12 |
| 15 | Avoid every mistake listed in the doc's section 13? | 13 |

Out of 30: **24+** matches the reference; **18–23** is typically solid senior with gaps for
staff; **below 18**, drill the gaps and redo. Coverage without the level signal is a checklist;
the level signal without coverage is charm. You need both.

## 12. The seven-week practice schedule

The root README's [24-week plan](../README.md) introduces every problem once, after its core
modules (first pass). This schedule is the **second, timed pass**, run **after the 24 weeks** as
the final sprint before your loop, or on its own by experienced candidates who already know the
modules (then do Week 0 first and read each problem's core modules as needed). It costs ~12
hours a week and covers all 43 problems.

| Week | Theme | Problems | Mock | Focus drill |
|---|---|---|---|---|
| 1 | Foundations and warm-ups | 01, 04, 21, 02, 25, 36 | 1 solo | Estimation chain under 4 minutes (`estimation_drill.hpp --quiz`) |
| 2 | Data and contention | 03, 26, 14, 19, 15, 42 | 1 peer | The trade-off sentence for every choice; access-pattern tables |
| 3 | Async and streams | 07, 08, 09, 18, 16, 35 | 1 solo | "Exactly-once" as mechanism; event time and watermarks |
| 4 | Geo, search and media | 13, 22, 10, 11, 27, 41 | 1 peer + 1 solo | Cost: one line of \$ arithmetic per design |
| 5 | Product and money | 05, 06, 17, 12, 20, 38 | 1 peer + 2 solo | Failure answers: detect, contain, recover, user impact |
| 6 | ML and data platforms | 29, 30, 33, 34, 37, 40 | 1 peer + 2 solo | Estimate in tokens/s, GPU memory and TB/day; name the feedback loop |
| 7 | Staff+ specials and the gaps | 23, 24, 28, 31, 32, 39, 43, then redo your three weakest | a mock most days, incl. two 60-minute ones and a past-project deep dive (`--deep-dive`) | Principal-only points; migration and ownership stories |

**A week** (about 12 hours standalone):

| Day | Session (~90 min) |
|---|---|
| 1–6 | One problem: 45-minute blank-page attempt, 30-minute comparison, 15-minute scorecard and gap log |
| 7 | The week's mock (section 11) on a problem drawn by `mock_interview.hpp` that you did not do this week; then fix the three most common gaps at their source |

**Adjusting it.** Behind schedule: drop to the eight in section 7 and keep the mocks; mocks
matter more than coverage. Targeting staff or principal: from week 3 of this pass, always reserve the last
five minutes for the wrap-up, where the principal points live. A specific company: re-weight with
the "over-practise" column in section 4.

**You are ready when** two consecutive randomly drawn mocks score at your target level with no
phase overrun above three minutes, and you can do any ★★☆ problem's estimates and high-level
design in 20 minutes from a blank page.

**The night before:** rewrite the section 5 cheat sheet from memory once and learn nothing new;
prepare your opening and wrap-up sentences (they are the same for every problem); have three
stories ready in case a round turns behavioural (a design you led, an outage you owned, a
decision you reversed; structure in [`../principal/`](../principal/README.md) section 14); in a
virtual loop, test the drawing tool. In the room, if one phase goes badly, the next is a fresh
start: interviewers grade the whole arc, and recovering visibly is itself evidence.

## 13. Resources

- Martin Kleppmann, *Designing Data-Intensive Applications* (O'Reilly, 2017): the mechanism
  depth behind almost every deep dive here.
- Alex Xu, *System Design Interview: An Insider's Guide* (2020), and Alex Xu and Sahn Lam,
  *System Design Interview: An Insider's Guide, Volume 2* (2022): many of the same problems at
  a senior level; compare their answers with the principal columns here.
- Betsy Beyer et al. (eds.), *Site Reliability Engineering* (Google/O'Reilly, 2016) and *The Site
  Reliability Workbook* (2018): SLOs, overload, capacity: https://sre.google/books/
- Amazon Builders' Library (timeouts and retries, load shedding, shuffle sharding, static
  stability): https://aws.amazon.com/builders-library/
- Donne Martin, *The System Design Primer* (open source, GitHub):
  https://github.com/donnemartin/system-design-primer
- Will Larson, *Staff Engineer* (2021) and Tanya Reilly, *The Staff Engineer's Path* (2022): what
  the staff and principal bar means at work, which is what the interview tries to predict.
- In this repo: the case-study index in [`../case_studies/`](../case_studies/README.md) for real
  systems and outages to cite, and [`../principal/`](../principal/README.md) for the judgement
  layer.
