# System Design from Scratch

Personal learning repo for system design, from the first back-of-the-envelope estimate
to the judgement of a principal engineer. Every mechanism is built from scratch, and every
build is checked.

## Goal

**Pass system-design interviews at top tech companies at the staff/principal bar, and design
real systems with confidence.**

Most system-design material is boxes and arrows: "put a cache here, add Kafka there". That
gets you through a junior loop. At staff and principal level the interviewer probes the next
layer down. Why does the cache need leases? What exactly does `acks=all` protect against? Why
does R + W > N still fail to give you linearizability? What is the p99 at 80% utilization?
What does the design cost per month? How would you migrate to it without downtime?

The answers are mechanisms, numbers and trade-offs, so this repo teaches them the way the
companion [ML repo](https://github.com/aman1117/ml) teaches models: **you build each mechanism
yourself in C++, line by line, and a check proves it correct.** You build an LSM-tree with a
write-ahead log and crash recovery, Raft fuzzed against partitions, a Dynamo-style quorum
store with vector clocks, CRDTs, a partitioned log with consumer groups, rate limiters,
HyperLogLog, Reed-Solomon erasure coding, a saga orchestrator, and more. Then you use them to
answer 43 interview problems at principal depth.

Does a formula stop you? The [maths repo](https://github.com/aman1117/math) explains every one that is used here, from zero.
Each module README names the lessons it needs.

## At a glance

| What | How much |
|---|---|
| Concept modules, each built from scratch and checked | 19 |
| C++20 without dependencies | @@FILES@@ files, ~@@LINES@@k lines |
| Check assertions, including negative controls | @@CHECKS@@, in 22 module checks, run by CI with GCC, Clang and Visual C++ |
| Build-mode targets (blank them, rebuild them, get graded) | 99, each proven graded in CI |
| Figures generated from the simulations | 175 |
| Mermaid diagrams, each parsed in CI | 229 |
| Module interview questions, tagged senior/staff/principal, with answers and follow-ups | 517 |
| Interview design docs at principal depth | 43, with 596 answered follow-ups and variants |
| Case studies | 151 in the modules, 19 postmortems, 17 end-to-end architectures |
| Papers, each mapped to the code that implements it or the exercise where you do | 101, plus 12 books and long-form reads |

## Modules

Work through these in order. Each module's README starts with its prerequisites.

### Part 1: Foundations

- [ ] Estimation: latency numbers, Little's law, queueing, tail latency, availability math: [`estimation/`](estimation/)
- [ ] Networking: DNS, TCP/TLS/HTTP/QUIC, load balancing, CDN, WebSockets, WebRTC and SFUs: [`networking/`](networking/)
- [ ] API design: idempotency, pagination, webhooks, versioning, REST/gRPC/GraphQL: [`api_design/`](api_design/)

### Part 2: Data

- [ ] Storage engines: logs, LSM-trees, B-trees, WAL, compaction, ARIES recovery, column stores: [`storage_engines/`](storage_engines/)
- [ ] Databases: data models, indexes, transactions, isolation levels, MVCC: [`databases/`](databases/)
- [ ] Caching: eviction policies (LRU to S3-FIFO), invalidation, stampedes, leases, hot keys, expiry: [`caching/`](caching/)
- [ ] Partitioning: consistent/rendezvous/jump hashing, rebalancing, hot keys, unique IDs: [`partitioning/`](partitioning/)
- [ ] Replication: leaders, quorums, clocks, anti-entropy, CRDTs, failure detectors (phi accrual, SWIM): [`replication/`](replication/)
- [ ] Consensus: linearizability, CAP, Raft, leases, fencing, 2PC: [`consensus/`](consensus/)

### Part 3: Asynchronous systems

- [ ] Messaging: queues vs logs, Kafka internals, delivery semantics, outbox: [`messaging/`](messaging/)
- [ ] Stream processing: MapReduce, event time, windows, watermarks, checkpoints, lakehouse tables: [`stream_processing/`](stream_processing/)

### Part 4: Reliability and operations

- [ ] Reliability: timeouts, retries with jitter, rate limiting, load shedding, graceful shutdown, cells: [`reliability/`](reliability/)
- [ ] Observability: percentiles and sketches, tracing, logging, SLOs, burn-rate alerts, A/B-test statistics: [`observability/`](observability/)
- [ ] Security: authentication, tokens, SSO federation, Zanzibar-style authorization, envelope encryption, tenant isolation, abuse: [`security/`](security/)

### Part 5: Building blocks

Study these in any order once Part 2 is done.

- [ ] Probabilistic data structures: Bloom, count-min, HyperLogLog, MinHash: [`probabilistic/`](probabilistic/)
- [ ] Search and geo: inverted indexes, BM25, typeahead, HNSW vector search, geohash, quadtrees: [`search_geo/`](search_geo/)
- [ ] Blob storage: object stores, content-defined chunking, Reed-Solomon, durability: [`blob_storage/`](blob_storage/)

### Part 6: Architecture and judgement

- [ ] Architecture: microservices, event sourcing, CQRS, sagas, cells, migrations, feature flags: [`architecture/`](architecture/)
- [ ] Principal: the interview framework, trade-offs, design docs, cost and capacity models: [`principal/`](principal/)

```
estimation ──> networking ──> api_design
     │
     └──> storage_engines ──> databases ──> caching ──> partitioning ──> replication ──> consensus
                                                                                            │
     ┌──────────────────────────────────────────────────────────────────────────────────────┘
     └──> messaging ──> stream_processing ──> reliability ──> observability ──> security
                                                                 │
     ┌───────────────────────────────────────────────────────────┘
     ├──> probabilistic · search_geo · blob_storage     (any order)
     └──> architecture ──> principal ──> interviews/ (practice until it is automatic)
```

### Part 7: Practice and evidence

- [`interviews/`](interviews/): the method (framework, time budget, level rubric) and **43
  full design docs** at principal depth: URL shortener, rate limiter, KV store, news feed,
  chat, Uber, YouTube, Dropbox, Ticketmaster, Kafka, payments, Google Docs, a stock exchange,
  an LLM serving platform, recommendations, A/B testing, ML training, video calls, vector
  search, a lakehouse, logging, feature flags, ad serving, fraud scoring, an LLM gateway, content
  moderation, maps, object storage and a cluster scheduler. Each one has estimates, APIs, data model,
  diagrams, deep dives, failure modes, cost, the difference between senior, staff and
  principal answers, follow-up questions with answers, and variants to practise.
- [`case_studies/`](case_studies/): every real-world case study in the repo, indexed by
  concept, plus deep dives on **famous outages** and on **real architectures end to end**.
- [`papers/`](papers/): the core papers (Dynamo, Bigtable, Spanner, Raft, Kafka, Memcache,
  Dapper, ...), each mapped to the section and the code in this repo that implements it,
  plus a reading log.
- [`projects/`](projects/): specs for larger builds you do yourself, combining modules: a
  Raft-replicated KV store over real sockets, a mini Kafka, a rate-limiting gateway and more,
  each with acceptance tests, a design-doc template, a load test and a failure log.

## Structure

Each module lives in its own folder with:

- `README.md`: the theory, built up from first principles with real numbers and
  derivations. It has **Mermaid diagrams** for architecture and flows, **plots** (in `images/`,
  generated by `make_figures.cpp` from the module's own simulations), **case studies** of real
  systems and outages, a **principal-level lens** (how senior, staff and principal answers
  differ), **25+ interview questions** tagged senior/staff/principal, each with an answer
  and the interviewer's likely follow-up, and **exercises** (break it, extend it, design with
  it, with success criteria)
- a **step-by-step terminal visual** (`*_visual.cpp`) that shows the mechanism as it happens
  (a Raft election message by message, an LSM write moving from WAL to SSTable, a token
  bucket draining)
- **from-scratch implementations** in plain C++20 of every mechanism the README teaches,
  usually running inside a deterministic discrete-event simulation. There are no
  dependencies: the small shared library in [`common/`](common/) (random numbers, JSON,
  HTTP, figures) is part of the repo
- a **check** (`*_check.cpp`) that proves the implementation right. It compares the code
  against brute force, a closed-form formula or an invariant over hundreds of randomized
  runs, and it includes **negative controls**: a deliberately broken variant (a lock
  without a fencing token, last-writer-wins with clock skew, retries without jitter) must
  fail the same test
- a **build mode**: `./run tools/build_mode start <module>` copies the module's code to
  `mine/<module>/` with its core functions blanked (signatures and the comments that describe
  them are kept), and `./run tools/build_mode check <module>` grades your implementation with
  the same check. `./run tools/build_mode verify` proves every build target is actually graded

`./run checks` runs every module's check in learning order, plus a docs check that verifies
every link, `#anchor`, image, formula, command, answered question and required section.
`./run tools/mermaid_check` parses every diagram with the real Mermaid parser (needs
Node.js, the only thing here that is not C++). CI runs all of it on Linux, macOS and Windows
on every push (see `.github/workflows/checks.yml`).

## How to study (a 24-week plan)

Plan on **about 12 hours a week on average for 24 weeks (~300 hours; 8.5–16 hours in any one
week)**. That is honest arithmetic: a module takes ~8.5 hours to read, run, build and answer
properly; a practice problem takes ~2.5 hours (a 45-minute blank-page attempt, about an hour
reading the reference design and scoring yourself, and a redo of your weakest section); and there
are 19 modules, 43 problems, a mock every other week (weekly from week 20) and two longer readings
from the companion ML repo. If your interview is sooner, take the fast track below.

**Week 0 (orientation, ~5 h).** Read this page; [`interviews/README.md`](interviews/README.md)
sections 1–5; and [`principal/`](principal/) sections 1–7 and 10 (the 45-minute framework, what
each level is graded on, the trade-off sentence, deciding under uncertainty, cost). Then attempt
[`01-url-shortener`](interviews/01-url-shortener.md) cold, estimates and high-level design only,
as a baseline you will compare against in week 7.

**A module week (8.5 h, plus ~2.5 h per practice problem; five sessions).**

| Session | Time | What you do |
|---|---|---|
| 1. Read | 2 h | README first half; run the `*_visual` program. Write down the one number or trade-off each section hinges on. |
| 2. Read and run | 2 h | Second half; run every script the "Suggested order" lists, then the `*_check`. Read the code the README quotes. |
| 3. Build | 2.5 h | `./run tools/build_mode start <module> <one target>` blanks one core function (the comment above it is the contract); implement it until `./run tools/build_mode check <module>` passes, then the next. `./run tools/build_mode list <module>` shows the targets; aim for two or three per week. Use `hint <module> <target>` only after 30 minutes stuck. |
| 4. Break and answer | 2 h | The first "break it" and first "extend it" exercises are core (each has an Observed block or success criteria to grade yourself); the rest are optional. Then answer the interview check **out loud, timed, before** opening each answer, including its follow-up. |
| 5. Apply | ~5 h | The week's practice problems (two at most) from a blank page in 45 minutes (use [`_template.md`](interviews/_template.md)); then read the reference doc and score yourself with its section 12 and [`interview_scorecard.md`](principal/templates/interview_scorecard.md). |

**Each problem comes after its core modules**: the two to four modules it is built on (listed
first in its "Concepts" line). The other modules its "Concepts" line names are used in passing;
when one of those is still ahead of you, read only the sections its "Prerequisite reading" line
names, which is part of the ~2.5 hours. The schedule below satisfies this for every problem, and
every in-repo module a "Prerequisite reading" line names is one you have already studied. Some
lines also point at the companion [ML repo](https://github.com/aman1117/ml): the two long ones are
scheduled as their own reading (~2–3 h each): its `serving` module sections 1–5 before problem 24
(week 14), and its `distributed` module sections 4, 7, 9–11, 13 and 16 before problem 31 (week 22).
The others (29, 30, 33, 37–39) name a few sections each; budget up to an extra hour for them if
you have not done the ML repo.

| Week | Module | Practice problems (from [`interviews/`](interviews/)) |
|------|--------|--------------------------------------------------------|
| 1 | `estimation` | estimation drills (`./run principal/estimation_drill`) |
| 2 | `networking` | redo the week-0 estimates for 01 |
| 3 | `api_design` | — |
| 4 | `storage_engines` | — |
| 5 | `databases` | — |
| 6 | `caching` | — |
| 7 | `partitioning` | 01 URL shortener (full); compare with your week-0 baseline |
| 8 | `replication`; `principal` sections 8–9 (the worked interview, three levels of answer: ~1.5 h, before your first mock) | 25 distributed cache |
| 9 | `consensus` | 03 key-value store, 04 unique IDs |
| 10 | `messaging` | 05 news feed, 06 chat |
| 11 | `stream_processing` | 15 message queue |
| 12 | `reliability` | 02 rate limiter, 07 notifications |
| 13 | `observability` | 16 metrics, 19 job scheduler |
| 14 | `security`; ML repo `serving` sections 1–5 (~2–3 h) | 24 LLM serving, 21 leaderboard |
| 15 | `probabilistic` | 18 ad click aggregator, 30 experimentation |
| 16 | `search_geo` | 08 typeahead, 13 proximity |
| 17 | `blob_storage` | 10 video streaming, 11 file sync |
| 18 | `architecture` | 14 ticket booking, 17 payments |
| 19 | `principal` (sections 11–end) | 20 collaborative editor, 26 hotel reservation |
| 20 | practice (no new module) | 12 ride hailing, 22 search engine, 29 recommendations, 09 web crawler |
| 21 | practice; review [`case_studies/`](case_studies/) | 27 Instagram, 28 CI/CD, 36 feature flags, 23 stock exchange |
| 22 | practice; ML repo `distributed` sections 4, 7, 9–11, 13, 16 (~2–3 h) | 31 ML training, 33 vector search / RAG, 34 lakehouse, 35 logging platform |
| 23 | practice | 37 ad serving, 38 fraud and risk, 39 LLM gateway, 40 content moderation |
| 24 | practice and mocks | 41 maps and navigation, 42 object storage, 43 cluster scheduler, 32 video calls |

Practice weeks hold four problems (~10 h) plus a mock. After week 24, before a real loop, redo
your three weakest problems from a blank page.

**Mock interviews** (~1.5 h each, included above). One solo mock (timer, recorded, scored with the
scorecard) every other week from week 9, weekly from week 20, and close to daily in the last two
weeks before a real loop. Mock on a problem you studied at least two weeks earlier, so you test
recall rather than reading: `./run principal/mock_interview --upto-week <this week − 2>`
draws only from problems the plan has already scheduled, `--studied 01,03,25` draws only from the
problems you list, and with both, the union.

**Optional tracks** (+3–4 h/week, or after week 24):
- [`papers/`](papers/): one paper a week, from the theme of the module you are on (its section 1
  groups them by module, and its "suggested order" picks one row for each week of this plan); log
  what you implemented.
- [`projects/`](projects/): larger builds you do yourself, one at a time. Realistically each takes
  40–120 hours, so at +4 h/week one project takes 10–30 weeks (a 40–60-hour project like project 1
  takes 10–15): run project 1 (URL shortener
  service) alongside the plan from about week 7, once its modules are done, and start project 2
  (Raft KV store) and the rest after week 24.

**Fast track (interview in ~9 weeks, ~15 h/week, 10–18 h depending on the week).** Every problem below comes after the module
sections it needs:

| Week | Read | Practice |
|---|---|---|
| 0 | as above | 01 baseline |
| 1 | `estimation`; `api_design` sections 3, 4 and 7 (idempotency, pagination, webhooks) | — |
| 2 | `caching`; `databases` sections on isolation anomalies and contended updates | — |
| 3 | `partitioning`; `replication` sections 1–5 and 9 (clocks) | 01, 25 |
| 4 | `consensus` sections 1–9 and 13 (Raft, leases, fencing); `networking` sections 7–9 and 13–14 (load balancing, WebSockets and fan-out); `principal` sections 8–9 | 04 |
| 5 | `messaging`; `storage_engines` sections 1–3 and 5 (logs, `fsync`, the WAL) | 05, 06 |
| 6 | `reliability`; `observability` sections on SLOs and burn-rate alerts | 02, 15 |
| 7 | `architecture` sections on event sourcing, sagas and the outbox; ML repo `serving` sections 1–5 | 14, 17, 24 |
| 8 | `principal` (the rest) | mocks; redo your two weakest |

Mock twice a week from week 5 of the fast track. `--upto-week` follows the 24-week plan, so draw
fast-track mocks with `./run principal/mock_interview --studied <problems you finished at least
a week ago>`.

### You are ready when

- [ ] You can estimate QPS, storage, bandwidth and machine count for any prompt in < 5
      minutes, and say where the estimate is fragile.
- [ ] For every component you draw, you can name its failure mode, how you'd detect it,
      and what the user sees.
- [ ] You can explain, without notes: LSM vs B-tree, the isolation anomalies, consistent
      hashing, quorums and why they're not linearizable, Raft's election restriction,
      exactly-once as at-least-once + idempotency, watermarks, token bucket vs sliding
      window, burn-rate alerts, Zanzibar-style authorization and envelope encryption,
      HyperLogLog, erasure coding, sagas, and why each exists.
- [ ] You can state each decision as "X gives us A at the cost of B; we accept that because
      C; we'd revisit if D", and do the cost arithmetic.
- [ ] You can do any of the 43 problems in 45 minutes from a blank page and land the
      principal-level points in its rubric.

## Setup

You need a C++20 compiler and [CMake](https://cmake.org/download/) 3.20 or newer. Nothing else.

| System | Install |
|---|---|
| macOS | `xcode-select --install`, then `brew install cmake` |
| Debian, Ubuntu | `sudo apt install g++ cmake` (GCC 11 or newer; Clang 15 or newer works too) |
| Windows | [Visual Studio 2022](https://visualstudio.microsoft.com/) with "Desktop development with C++" (it includes CMake) |

Run these commands from the repository root. `./run` builds the program first if needed (the first time takes about a
minute), then starts it.

```bash
./run consensus/raft_visual        # one program: folder/name
./run checks                       # every module's check, in learning order, and the docs check
./run checks caching consensus     # just some modules
```

On Windows, use PowerShell and `.\run.ps1` instead of `./run`, with the same arguments.

Two more things that help when you change the code yourself:

- `LAB_SAFE=1 ./run <program>` stops at the first memory error and names the line (macOS and Linux).
- Every program explains its options with `--help`.

Each folder's `README.md` has a "Suggested order" for its programs.
