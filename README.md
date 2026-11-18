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
answer 28 classic interview problems at principal depth.

## Planned modules

Work through these in order. Each module's README starts with its prerequisites.

### Part 1: Foundations

- [ ] Estimation: latency numbers, Little's law, queueing, tail latency, availability math: [`estimation/`](estimation/)
- [ ] Networking: DNS, TCP/TLS/HTTP/QUIC, load balancing, CDN, WebSockets: [`networking/`](networking/)
- [ ] API design: idempotency, pagination, webhooks, versioning, REST/gRPC/GraphQL: [`api_design/`](api_design/)

### Part 2: Data

- [ ] Storage engines: logs, LSM-trees, B-trees, WAL, compaction, column stores: [`storage_engines/`](storage_engines/)
- [ ] Databases: data models, indexes, transactions, isolation levels, MVCC: [`databases/`](databases/)
- [ ] Caching: eviction policies, invalidation, stampedes, leases, hot keys: [`caching/`](caching/)
- [ ] Partitioning: consistent/rendezvous/jump hashing, rebalancing, hot keys, unique IDs: [`partitioning/`](partitioning/)
- [ ] Replication: leaders, quorums, clocks, vector clocks, anti-entropy, CRDTs: [`replication/`](replication/)
- [ ] Consensus: linearizability, CAP, Raft, leases, fencing, 2PC: [`consensus/`](consensus/)

### Part 3: Asynchronous systems

- [ ] Messaging: queues vs logs, Kafka internals, delivery semantics, outbox: [`messaging/`](messaging/)
- [ ] Stream processing: MapReduce, event time, windows, watermarks, checkpoints: [`stream_processing/`](stream_processing/)

### Part 4: Reliability and operations

- [ ] Reliability: timeouts, retries with jitter, rate limiting, load shedding, cells: [`reliability/`](reliability/)
- [ ] Observability: percentiles and sketches, tracing, SLOs, burn-rate alerts: [`observability/`](observability/)
- [ ] Security: authentication, tokens, Zanzibar-style authorization, envelope encryption, tenant isolation, abuse: [`security/`](security/)

### Part 5: Building blocks

Study these in any order once Part 2 is done.

- [ ] Probabilistic data structures: Bloom, count-min, HyperLogLog, MinHash: [`probabilistic/`](probabilistic/)
- [ ] Search and geo: inverted indexes, BM25, typeahead, geohash, quadtrees: [`search_geo/`](search_geo/)
- [ ] Blob storage: object stores, content-defined chunking, Reed-Solomon, durability: [`blob_storage/`](blob_storage/)

### Part 6: Architecture and judgement

- [ ] Architecture: microservices, event sourcing, CQRS, sagas, cells, migrations: [`architecture/`](architecture/)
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

- [`interviews/`](interviews/): the method (framework, time budget, level rubric) and **28
  full design docs** at principal depth: URL shortener, rate limiter, KV store, news feed,
  chat, Uber, YouTube, Dropbox, Ticketmaster, Kafka, payments, Google Docs, a stock exchange,
  an LLM serving platform and more. Each one has estimates, APIs, data model, diagrams, deep
  dives, failure modes, cost, the difference between senior, staff and principal answers,
  and follow-up questions with answers.
- [`case_studies/`](case_studies/): every real-world case study in the repo, indexed by
  concept, plus deep dives on **famous outages** and on **real architectures end to end**.
- [`papers/`](papers/): the core papers (Dynamo, Bigtable, Spanner, Raft, Kafka, Memcache,
  Dapper, ...), each mapped to the section and the code in this repo that implements it,
  plus a reading log.
- [`projects/`](projects/): larger builds that combine modules, such as a Raft-replicated
  KV store, a mini Kafka or a rate-limiting gateway, each with a design doc, load test and
  write-up.

## Structure

Each module lives in its own folder with:

- `README.md`: the theory, built up from first principles with real numbers and
  derivations. It has **Mermaid diagrams** for architecture and flows, **plots** (in `images/`,
  generated by `make_figures.py` from the module's own simulations), **case studies** of real
  systems and outages, a **principal-level lens** (how senior, staff and principal answers
  differ), **25 interview questions with answers**, and **exercises** (break it, extend it,
  design with it)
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

`python run_checks.py` runs every module's check in learning order, plus a docs check that
verifies every link, `#anchor`, image, answered question and required section.
`python tools/mermaid_check.py` parses every diagram with the real Mermaid parser (needs
Node.js). CI runs both on every push (see `.github/workflows/checks.yml`). Everything except
`make_figures.py` uses only the Python standard library.

## How to study (a 16-week plan)

About 8–10 hours a week. Each module takes 4–6 sessions: read, run, break, answer.

| Weeks | Modules | Practice problems (from `interviews/`) |
|-------|---------|----------------------------------------|
| 1 | `estimation`, `networking` | 01 URL shortener (estimates only) |
| 2 | `api_design`, `storage_engines` | 01 URL shortener (full), 04 unique IDs |
| 3 | `databases`, `caching` | 21 leaderboard, 25 distributed cache |
| 4 | `partitioning`, `replication` | 03 key-value store |
| 5 | `consensus` | 19 job scheduler, 26 hotel reservation |
| 6 | `messaging` | 07 notifications, 15 message queue |
| 7 | `stream_processing` | 18 ad click aggregator, 08 typeahead |
| 8 | `reliability` | 02 rate limiter, 14 ticket booking |
| 9 | `observability`, `security` | 16 metrics and monitoring |
| 10 | `probabilistic`, `search_geo` | 09 web crawler, 13 proximity, 22 search |
| 11 | `blob_storage` | 10 video streaming, 11 file sync, 27 Instagram |
| 12 | `architecture` | 17 payments, 28 CI/CD platform |
| 13 | `principal` | 05 news feed, 06 chat |
| 14 | review `case_studies/` | 12 ride hailing, 20 collaborative editor |
| 15 | mock interviews (2/week) | 23 stock exchange, 24 LLM serving platform |
| 16 | mock interviews, weak spots | redo your three weakest problems from a blank page |

The loop for every module:

1. **Read** a section of the README. Write down the one number or trade-off it hinges on.
2. **Run** the visual, then the check. Read the code the README quotes.
3. **Break** it: do the "break it" exercises and watch the check fail for the reason you
   predicted.
4. **Answer** the interview questions out loud, timed, *before* opening the answers.
5. **Apply** it: do the module's practice problem from a blank page, in 45 minutes, using
   the framework in [`interviews/`](interviews/). Then compare your answer with the
   reference doc and its senior/staff/principal table.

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
- [ ] You can do any of the 28 problems in 45 minutes from a blank page and land the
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
