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
yourself, line by line, and a check proves it correct.** You build an LSM-tree with a
write-ahead log and crash recovery, Raft fuzzed against partitions, a Dynamo-style quorum
store with vector clocks, CRDTs, a partitioned log with consumer groups, rate limiters,
HyperLogLog, Reed-Solomon erasure coding, a saga orchestrator, and more. Then you use them to
answer 36 interview problems at principal depth.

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

- [`interviews/`](interviews/): the method (framework, time budget, level rubric) and **36
  full design docs** at principal depth: URL shortener, rate limiter, KV store, news feed,
  chat, Uber, YouTube, Dropbox, Ticketmaster, Kafka, payments, Google Docs, a stock exchange,
  an LLM serving platform, recommendations, A/B testing, ML training, video calls, vector
  search, a lakehouse, logging and feature flags. Each one has estimates, APIs, data model,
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
  generated by `make_figures.py` from the module's own simulations), **case studies** of real
  systems and outages, a **principal-level lens** (how senior, staff and principal answers
  differ), **25+ interview questions** tagged senior/staff/principal, each with an answer
  and the interviewer's likely follow-up, and **exercises** (break it, extend it, design with
  it, with success criteria)
- a **step-by-step terminal visual** (`*_visual.py`) that shows the mechanism as it happens
  (a Raft election message by message, an LSM write moving from WAL to SSTable, a token
  bucket draining)
- **from-scratch implementations** in plain Python (standard library only) of every
  mechanism the README teaches, usually running inside a deterministic discrete-event
  simulation
- a **check** (`*_check.py`) that proves the implementation right. It compares the code
  against brute force, a closed-form formula or an invariant over hundreds of randomized
  runs, and it includes **negative controls**: a deliberately broken variant (a lock
  without a fencing token, last-writer-wins with clock skew, retries without jitter) must
  fail the same test
- a **build mode**: `python tools/build_mode.py start <module>` copies the module's code to
  `mine/<module>/` with its core functions blanked (signatures and docstrings kept), and
  `python tools/build_mode.py check <module>` grades your implementation with the same
  check. `python tools/build_mode.py verify` proves every build target is actually graded

`python run_checks.py` runs every module's check in learning order, plus a docs check that
verifies every link, `#anchor`, image, answered question and required section.
`python tools/mermaid_check.py` parses every diagram with the real Mermaid parser (needs
Node.js). CI runs both on every push (see `.github/workflows/checks.yml`). Everything except
`make_figures.py` uses only the Python standard library.

## How to study (a 20-week plan)

Plan on **about 12 hours a week for 20 weeks** (~240 hours). That is honest arithmetic, not a
pep talk: a module takes ~9 hours to read, run, build and answer properly, and 36 problems at
~1.5 hours each (attempt + review) add ~55 hours. If your interview is sooner, take the fast
track below.

**Week 0 (orientation, ~4 h).** Read this page, [`interviews/README.md`](interviews/README.md)
sections 1–5 and [`principal/`](principal/) sections 1–4 (the 45-minute framework and what each
level is graded on). Then attempt [`01-url-shortener`](interviews/01-url-shortener.md) cold,
estimates and high-level design only, as a baseline you will compare against in week 6.

**A module week (~12 h, five sessions).**

| Session | Time | What you do |
|---|---|---|
| 1. Read | 2 h | README first half; run the `*_visual.py`. Write down the one number or trade-off each section hinges on. |
| 2. Read and run | 2 h | Second half; run every script the "Suggested order" lists, then the `*_check.py`. Read the code the README quotes. |
| 3. Build | 3 h | `python tools/build_mode.py start <module>` blanks the module's core functions; implement them until `python tools/build_mode.py check <module>` passes. Use `hint` only after 30 minutes stuck on one function. |
| 4. Break and answer | 2 h | The first "break it" and first "extend it" exercises are core; the rest are optional. Then answer the interview check **out loud, timed, before** opening each answer, including its follow-up. |
| 5. Apply | 3 h | The week's practice problems (two at most) from a blank page in 45 minutes (use [`_template.md`](interviews/_template.md)); then read the reference doc and score yourself with its section 12 and [`interview_scorecard.md`](principal/templates/interview_scorecard.md). |

Every practice problem is scheduled **after** the modules it depends on:

| Week | Module | Practice problems (from [`interviews/`](interviews/)) |
|------|--------|--------------------------------------------------------|
| 1 | `estimation` | estimation drills (`python principal/estimation_drill.py`) |
| 2 | `networking`, `api_design` (two lighter modules) | redo the week-0 estimates for 01 |
| 3 | `storage_engines` | — |
| 4 | `databases` | — |
| 5 | `caching` | — |
| 6 | `partitioning` | 01 URL shortener (full); compare with your week-0 baseline |
| 7 | `replication` | 03 key-value store, 25 distributed cache |
| 8 | `consensus` | 04 unique IDs, 20 collaborative editor |
| 9 | `messaging` | 05 news feed, 06 chat |
| 10 | `stream_processing` | 15 message queue |
| 11 | `reliability` | 02 rate limiter, 07 notifications |
| 12 | `observability` | 16 metrics, 24 LLM serving |
| 13 | `security`, `probabilistic` | 18 ad click aggregator, 21 leaderboard |
| 14 | `search_geo` | 08 typeahead, 13 proximity |
| 15 | `blob_storage` | 10 video streaming, 11 file sync |
| 16 | `architecture` | 14 ticket booking, 17 payments |
| 17 | `principal` (sections 5–end; a lighter week) | 19 job scheduler, 22 search engine, 26 hotel reservation, 30 experimentation |
| 18 | review [`case_studies/`](case_studies/) | 12 ride hailing, 27 Instagram, 28 CI/CD, 36 feature flags |
| 19 | weak spots from your scorecards | 09 web crawler, 23 stock exchange, 29 recommendations, 31 ML training |
| 20 | mock interviews | 32 video calls, 33 vector search / RAG, 34 lakehouse, 35 logging platform |

After week 20, before a real loop: redo your three weakest problems from a blank page.

**Mock interviews.** One solo mock (timer, recorded, scored with the scorecard) every other
week from week 8, weekly from week 16, and close to daily in the last two weeks before a real
loop. Pick a problem you studied at least two weeks earlier, so you test recall rather than
reading. [`principal/mock_interview.py`](principal/) picks one and runs the clock.

**Optional tracks** (+3–4 h/week, or after week 20):
- [`papers/`](papers/): one paper a week, in the order of the module you are on; log it.
- [`projects/`](projects/): specs for larger builds you do yourself. Project 1 (URL
  shortener service) fits after week 6, project 2 (Raft KV store) after week 8, project 3
  (mini Kafka) after week 10, the rate-limiting gateway after week 11.

**Fast track (interview in ~8 weeks, ~15 h/week).** Week 0 as above, then `estimation`,
`caching`, `partitioning`, `replication`, `consensus` (sections 1–7), `messaging`,
`reliability` and `principal`, one per week, skipping build mode except for consensus and
caching. Practice 01, 03, 05, 06, 02, 15, 14, 17 and 24 in that order, and mock twice a week
from week 5.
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
- [ ] You can do any of the 36 problems in 45 minutes from a blank page and land the
      principal-level points in its rubric.

## Setup

Run these commands from the repository root. Python 3.9 and 3.11 are tested (CI runs both).
Only `make_figures.py` needs the packages; everything else is standard library.

### Windows (PowerShell)

```powershell
python -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r requirements.txt
.\.venv\Scripts\python.exe run_checks.py                 # every check, in learning order
.\.venv\Scripts\python.exe consensus\raft_visual.py      # one module's visual
```

### macOS / Linux

```bash
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -r requirements.txt
python run_checks.py                       # every module's check + the docs check
python run_checks.py caching consensus     # just some modules
python consensus/raft_visual.py            # or one script at a time
```

Each folder's `README.md` has a "Suggested order" for its scripts.
