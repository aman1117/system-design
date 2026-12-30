# Projects: ship real distributed systems, one at a time

The module folders teach one mechanism each, inside a deterministic simulation. This folder is
where those mechanisms leave the simulator: **real processes, real sockets, real disks, real
`kill -9`**, a load test against an SLO, faults injected on purpose, and a checker that proves
the system kept its promise anyway. That is the evidence a staff or principal loop looks for:
not "I read the Raft paper", but "here is my Raft store, the partition schedule, the checker
that found my stale-read bug, and the fix".

> **Prerequisite:** the modules each project builds on (listed in the roadmap). Every project
> reuses code you already understand; don't reach for etcd, Kafka or Redis to do the part the
> project is about.
> **Templates:** [`_template/`](_template/) for the project page, the one-page design doc and the
> failure log; [`../principal/templates/design_doc.md`](../principal/templates/design_doc.md) for
> the long-form design doc.

## Files

| File | What it is |
|------|------------|
| `README.md` | This page: the rules, what "done" means, the roadmap of eight projects. |
| [`02-raft-kv/`](02-raft-kv/) | Project 2, started: the test harness is complete, the Raft server is yours to write. |
| `_template/README.md` | Copy this to start a project: how to run it, the results tables, the write-up skeleton. |
| `_template/design_doc.md` | The one-page spec you write **before** the code: SLOs, estimates, API, data model, failure modes, rollout. |
| `_template/failure_log.md` | The running log of every failure found by the load test, the nemesis or the checker. |

### How to start a project

1. `Copy-Item -Recurse projects\_template projects\01-<short-name>` (or `cp -r` on Linux/macOS).
2. Fill in `design_doc.md` **before writing any code**: the SLOs, the estimates, and the
   correctness property your checker will test. If you can't state the property, you don't
   understand the system yet.
3. Copy the module files you need into the project folder **together with their checks**
   (modules stay self-contained; the copy keeps its guarantees because its check comes along).
   Every `*.cpp` file in that folder is its own program (`./run projects/01-<short-name>/<file>`
   builds and starts it); code that several programs share goes into `*.hpp` files.
4. Week 1: a walking skeleton that runs end to end from one command (servers, load generator,
   history recorder, checker, report). Then add the hard part one step at a time, keeping the
   checker green.
5. Load test, run the nemesis, log every failure, write it up (template section 6), tick it off
   below.

---

## 1. The rules

- **One project at a time, with a fixed scope and date.** Budget honestly: a project here is
  40–120 hours (the Raft store with its nemesis and linearizability harness is at the top of that
  range). At +4 hours a week alongside the root README's 24-week plan that is one project every
  10–30 weeks (10–15 for a 40–60-hour project like project 1; in practice: project 1 alongside the plan from about week 7, once its modules are
  done; project 2 and the rest after week 24); full-time, one every 1–3 weeks. Cut features,
  never the checker, the load test or the fault injection.
- **Design doc first, with SLOs.** Numbers, not adjectives: "p99 GET ≤ 10 ms at 5,000 req/s on
  3 nodes; no acknowledged write lost with one node down; recovery within 5 s". Use
  [`../estimation/`](../estimation/) to size it and [`../principal/`](../principal/) to review it.
- **Real processes over real sockets.** Each node is an OS process listening on `127.0.0.1`
  (port 0 in tests, so runs never collide). Real files and real `fsync`. The module's simulation
  is your *reference model*: when the real system and the simulation disagree, find out why.
- **No wrappers that hide the mechanism.** C++20 with its standard library first, plus this repo's
  [`common/`](../common/) for plumbing: TCP sockets and a small HTTP server (`net.hpp`), starting
  and stopping node processes (`process.hpp`), JSON, options, plots. `fsync` and `kill` come from
  the operating system. Never use a library for the part the project teaches.
- **A checker proves correctness.** Every run records a history (invoke and complete events with
  real timestamps) and a checker judges it: [`../consensus/linearizability.hpp`](../consensus/linearizability.hpp)
  for registers and KV stores, an invariant (no acknowledged write lost, counts equal the batch
  recomputation, no message processed twice) or a reference model. Include a **negative
  control**: the system with one mechanism disabled must fail the same checker, or the checker
  has no teeth.
- **Load test before "done".** An *open-loop* generator: requests leave on a schedule, not after the
  previous reply. A client that waits for each reply sends 1 slow request during a 1 s stall
  instead of the 1,000 that were due at 1,000 req/s, so its p99 hides the stall (**coordinated
  omission**: [`../estimation/`](../estimation/) exercise 8). Report p50/p99/p999 and error rate at
  the target load and beyond, until the SLO breaks.
- **Fault injection before "done".** A nemesis that runs on a seeded schedule: `kill -9` and
  restart, partitions and delays through a TCP proxy between nodes, a full disk or a failing
  `fsync`, clock skew through an injected clock. Same seed, same schedule.
- **Failures are the product.** Keep `failure_log.md` current. Each entry has a reproduction
  (seed + nemesis schedule) and becomes a regression run.
- **Write it up.** A README a stranger can run with one command, the honest numbers, the
  failures found, and "what I would do next".

## 2. What "done" means (checklist for every project)

- [ ] `design_doc.md` written before the code: SLOs, estimates, API, data model, failure modes
- [ ] One command starts the cluster, runs the load and the nemesis, runs the checker, writes the report
- [ ] Checker passes on ≥ 100 seeded nemesis runs, and the negative control fails it (0 failures in $n$ runs only shows that the failure rate is below about $3/n$, with 95% confidence: 3% for 100 runs, 1.5% for 200)
- [ ] Load test: p50/p99/p999, throughput and error rate at the target load for ≥ 10 minutes, plus the knee (the load at which p99 breaks the SLO)
- [ ] Every failure mode in the design doc injected at least once; recovery time measured
- [ ] `/metrics` endpoint in Prometheus text format and one SLO burn-rate alert rule ([`../observability/`](../observability/))
- [ ] A short runbook: restart a node, add a node, recover from a lost disk
- [ ] `failure_log.md` with ≥ 5 real failures, each with a reproduction and a regression run
- [ ] Write-up with numbers, the trade-offs you made, and what you would do next

## 3. Roadmap

Each project combines several modules and goes beyond them: real concurrency, real time, real
crashes. Projects 2, 3 and 5 are the core; 1 is the warm-up; 4, 6 and 7 reuse earlier projects
as components; 8 is a design-only capstone.

```mermaid
flowchart LR
    EST["estimation, networking, api_design"] --> P1["1 URL shortener"]
    CACHE["caching, partitioning"] --> P1
    CONS["consensus"] --> P2["2 Raft KV store"]
    MSG["messaging"] --> P3["3 Mini Kafka"]
    REL["reliability"] --> P4["4 Rate-limiting gateway"]
    P2 --> P4
    REPL["replication, partitioning"] --> P5["5 Dynamo-style store"]
    STREAM["stream_processing, probabilistic"] --> P6["6 Ad-click aggregator"]
    P3 --> P6
    OBS["observability, storage_engines"] --> P7["7 Observability stack"]
    P1 --> P7
    ARCH["architecture, principal"] --> P8["8 Multi-region capstone"]
    P5 --> P8
    P7 --> P8
```

| # | Project | The promise the checker tests |
|---|---------|-------------------------------|
| 1 | **URL shortener service**: real HTTP server, cache, p99 SLO | p99 within SLO at the target load; no duplicate codes; idempotent creates |
| 2 | **Raft-replicated KV store** over sockets | Every history linearizable under partitions and crashes |
| 3 | **Mini Kafka** with consumer groups and an exactly-once consumer | No acknowledged message lost with `acks=all`; output = input exactly once |
| 4 | **Rate-limiting API gateway**: distributed limiter, load shedding | Limits within a stated overshoot; no collapse at 3x overload |
| 5 | **Dynamo-style store**: hinted handoff, Merkle anti-entropy | No acknowledged write lost; replicas converge after heal |
| 6 | **Streaming ad-click aggregator**: watermarks, exactly-once sink | Counts equal the batch recomputation exactly, through crashes |
| 7 | **Observability stack**: agent, Gorilla TSDB, burn-rate alerts | `rate()` exact across resets; alerts fire within the predicted detection time |
| 8 | **Capstone**: multi-region design with cells and a migration plan | Every number re-derivable; every migration step reversible |

### Project 1: URL shortener service

- **Builds on:** [`../estimation/`](../estimation/) (sizing, `queue_sim.hpp` to predict the
  knee), [`../api_design/`](../api_design/) (`idempotency.hpp` for create, error model),
  [`../caching/`](../caching/) (`policies.hpp`, `stampede.hpp`), [`../partitioning/`](../partitioning/)
  (`ids.hpp` for short codes), [`../networking/`](../networking/) (keep-alive, connection reuse).
  Interview twin: [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md).
- **What you build:** `POST /links` (idempotency key), `GET /{code}` → 301/302, a store (`LogKV`
  from [`../storage_engines/`](../storage_engines/); one process owns its files), a cache with
  single-flight refills, an open-loop load generator with Zipf link popularity, `/metrics`.
- **The hard part:** p99 under load, not the mean. Find and explain your server's knee (one thread
  per connection vs an event loop, connection handling, lock contention); a hot link expiring must
  not stampede the store.
- **Acceptance tests:** p99 redirect latency within your SLO at the target load for 10 minutes;
  the measured knee within 20% of the M/M/c prediction from `queue_sim.hpp` using your measured
  service time (random arrivals, c workers: the queue explodes as arrival rate × service time
  approaches c); 0 duplicate codes in 10 million creates across 4 processes ($n$ random codes of
  $L$ characters out of 62 give about $n^2 / (2 \cdot 62^L)$ duplicates: 14 for $L = 7$, 0.004 for
  $L = 9$; so take codes from a counter, or let the store refuse a code that is taken); a retried
  create with the same key returns the same code; flushing the cache at peak causes at most one
  store read per hot key per refill.

### Project 2: Raft-replicated key-value store

**The harness is ready** in [`02-raft-kv/`](02-raft-kv/): real processes, a proxy on every link, the nemesis, recording clients, the judge and the load
generator, tested against planted bugs. What is missing is the store itself, `raft_server.cpp`. That part is yours.

- **Builds on:** [`../consensus/`](../consensus/) (`raft.hpp` turned into real processes,
  `linearizability.hpp` as the judge), [`../storage_engines/`](../storage_engines/) (a WAL with
  `fsync`, snapshots). Interview twin: [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md).
- **What you build:** 3 or 5 node processes speaking length-prefixed messages over TCP;
  `currentTerm`, `votedFor` and the log `fsync`ed before replying; snapshots; client sessions;
  ReadIndex reads; a nemesis-controlled TCP proxy on every link; a Jepsen-style runner where
  concurrent clients record histories while the nemesis partitions, kills and restarts nodes.
- **The hard part:** what the simulation let you skip: real timeouts racing real `fsync`
  latency, a crash between append and acknowledge, a retried write whose first attempt
  committed, a stale leader that still believes it leads.
- **Acceptance tests:** ≥ 200 seeded nemesis runs of 60 s each with 0 linearizability violations;
  the negative control (`ReadMode::Local`: leaders answer reads from local state) is caught by
  the checker; after a leader `kill -9`, writes resume within 2x the maximum election timeout; no
  acknowledged write lost after killing all nodes at once and restarting them; write p50/p99
  reported for 3 and 5 nodes, compared with `quorum_latency.hpp`.

### Project 3: Mini Kafka over the network

- **Builds on:** [`../messaging/`](../messaging/) (`log_broker.hpp`, `consumer_group.hpp`,
  `transactions.hpp`), [`../replication/`](../replication/) (leader/follower),
  [`../storage_engines/`](../storage_engines/) (segment files). Interview twin:
  [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md).
- **What you build:** brokers with segment files and an offset index; `acks=0/1/all` and an
  idempotent producer; follower fetch, ISR and high watermark; a group coordinator with
  generations and fenced commits; a read-process-write consumer that is exactly-once
  (transactional offsets, or an idempotent sink keyed by `(partition, offset)`).
- **The hard part:** leader change. Followers must truncate to the right point (leader epochs),
  nothing above the old high watermark may have been acknowledged with `acks=all`, and zombie
  consumers from an old generation must not commit.
- **Acceptance tests:** with `acks=all` and `min.insync.replicas=2`, 0 acknowledged messages
  lost across 100 nemesis runs (broker kills, partitions); with `acks=1` the same runs lose
  messages (negative control); per-key order preserved for every consumer; the exactly-once
  pipeline's output equals its input exactly after crashes every 10 s; throughput vs batch size
  and `linger` curves compared with `messaging/sizing.hpp`.

### Project 4: Rate-limiting API gateway

- **Builds on:** [`../reliability/`](../reliability/) (`rate_limiters.hpp`, `resilience.hpp`,
  `metastable.hpp`), [`../api_design/`](../api_design/) (429, `Retry-After`, idempotency),
  project 2 as the shared store. Interview twin: [`../interviews/02-rate-limiter.md`](../interviews/02-rate-limiter.md).
- **What you build:** N gateway processes in front of a fixed-capacity backend; per-key GCRA or
  token-bucket limits enforced across gateways (local buckets + sync, or a central counter);
  timeouts, retry budgets and a circuit breaker; shedding by queue delay or concurrency; priorities.
- **The hard part:** a shared limit trades accuracy, latency and availability. Decide fail-open
  vs fail-closed per tier when the store is down, and keep goodput up at 3x capacity.
- **Acceptance tests:** with 4 gateways, admitted traffic per key within your stated overshoot
  bound (for example ≤ 5% over the limit); at 3x overload, goodput ≥ 90% of backend capacity and
  admitted-request p99 within SLO; without shedding the same run collapses (negative control);
  killing the limiter store produces exactly the configured fail mode; a 10-s backend outage
  does not turn into a retry storm (calls per second stay under the retry budget).

### Project 5: Dynamo-style store

- **Builds on:** [`../replication/`](../replication/) (`leaderless.hpp`, `merkle.hpp`, `clocks.hpp`),
  [`../partitioning/`](../partitioning/) (`hashing.hpp` with virtual nodes),
  [`../probabilistic/`](../probabilistic/) (bloom filters for the storage layer), and the Cassandra
  row of [`../papers/`](../papers/) (an accrual failure detector).
- **What you build:** processes on a consistent-hash ring; per-request N/R/W; vector clocks and
  siblings; sloppy quorum with hinted handoff; read repair; Merkle anti-entropy on a timer;
  gossip membership with a failure detector; node join and leave.
- **The hard part:** proving availability did not cost durability: hinted writes must reach
  their home replicas after the heal, concurrent writes survive as siblings, and anti-entropy
  converges without shipping the whole keyspace.
- **Acceptance tests:** across 100 nemesis runs, every acknowledged write is present (as a value
  or a sibling) after heal + one anti-entropy round; replicas converge (identical Merkle roots)
  within the anti-entropy interval; measured staleness vs time matches `pbs_consistency` for your
  latency distribution; anti-entropy bytes after 1% divergence are a small fraction of a full
  copy (give the Merkle tree far more leaves than there are changed keys: 1,000 changed keys touch
  62% of 1,024 leaves but under 1% of 131,072); last-writer-wins on skewed clocks loses writes in
  the same runs (negative control).

### Project 6: Streaming ad-click aggregator

- **Builds on:** [`../stream_processing/`](../stream_processing/) (`stream.hpp`, `checkpoint.hpp`),
  [`../probabilistic/`](../probabilistic/) (`cms.hpp`, `hll.hpp`), project 3 as the log. Interview
  twin: [`../interviews/18-ad-click-aggregator.md`](../interviews/18-ad-click-aggregator.md).
- **What you build:** a click generator (out of order, duplicate click ids, bursts) writing to
  your mini Kafka; an aggregator with event-time one-minute windows, a watermark, allowed
  lateness and a side output; checkpoints to disk; a transactional upsert sink keyed by
  `(ad, minute)`; a batch job that recomputes the truth.
- **The hard part:** exactly-once is end to end: a crash between sink write and checkpoint, a
  duplicate an hour late, an idle partition stalling the watermark must all leave counts exact.
- **Acceptance tests:** after an hour with `kill -9` of a random process every 30 s, per-(ad,
  minute) counts equal the batch recomputation exactly; p99 freshness (event to visible count)
  within your SLO; clicks later than the allowed lateness land in the side output, never silently
  dropped; a non-transactional sink double-counts in the same runs (negative control); unique
  users per ad from HLL within 3 standard errors for at least 99% of the ads (even a correct sketch
  stays within 1 standard error only about 70% of the time).

### Project 7: Observability stack

- **Builds on:** [`../observability/`](../observability/) (`metrics.hpp`, `gorilla.hpp`,
  `sketches.hpp`, `slo.hpp`), [`../storage_engines/`](../storage_engines/) (blocks, index,
  compaction), project 1 as the monitored service. Interview twin:
  [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md).
- **What you build:** an agent scraping `/metrics` from projects 1–6; a TSDB with an in-memory
  head, Gorilla-compressed 2-hour blocks on disk, a label → series index, retention and
  downsampling; `rate()` and `histogram_quantile()`; multi-window burn-rate alerts.
- **The hard part:** a label with user ids must be rejected, not take the TSDB down; `rate()`
  across a restart must equal the truth; alerts must page on a real burn, not on a deploy blip.
- **Acceptance tests:** bytes per sample on real scrapes close to Gorilla's 1.37; `rate()` equals
  a reference computed from raw samples, including counter resets; on injected incidents the
  alert fires within the detection time predicted by `slo.hpp` and stays silent through a
  simulated quiet week; ingest rate and query p99 for a 10,000-series workload reported.

### Project 8: Capstone, a multi-region design with cells and a migration plan

- **Builds on:** [`../architecture/`](../architecture/) (`cells.hpp`, `regions.hpp`,
  `migration.hpp`), [`../principal/`](../principal/) (`cost_model.hpp`, `capacity.hpp`, all
  templates), projects 5 and 7.
- **What you build:** a principal-level design doc (long form:
  [`../principal/templates/design_doc.md`](../principal/templates/design_doc.md)) taking project
  5 (or 2) from one region to three: what is per cell and what is global, the cell router,
  RPO/RTO per data type (`regions.hpp`), deploy blast radius (`cells.hpp`), the migration with CDC,
  verification and rollback (`migration.hpp`), cost (`cost_model.hpp`), two ADRs. Then one toy
  experiment: two local "regions" 70 ms apart; measure failover loss against `failover_loss` from
  [`../architecture/`](../architecture/).
- **The hard part:** judgement, not code. Saying what you will not do, sequencing the migration
  so every step is reversible, and putting a number on every claim.
- **Acceptance tests:** the doc passes
  [`../principal/templates/design_review_checklist.md`](../principal/templates/design_review_checklist.md)
  reviewed by someone else; every number in it comes from a script you can re-run; the
  measured failover loss is within 2x of the formula; the migration plan has a rollback and a
  success metric for every step; a one-page game-day script for a region evacuation.

### Status

- [ ] 01 — URL shortener service
- [ ] 02 — Raft-replicated KV store
- [ ] 03 — Mini Kafka
- [ ] 04 — Rate-limiting API gateway
- [ ] 05 — Dynamo-style store
- [ ] 06 — Streaming ad-click aggregator
- [ ] 07 — Observability stack
- [ ] 08 — Multi-region capstone

## 4. The shared harness (build it once, reuse it everywhere)

Projects 2–7 need the same four tools. They are built in [`02-raft-kv/`](02-raft-kv/); copy them forward:

| Tool | What it does | File in `02-raft-kv/` |
|------|--------------|-----------|
| Open-loop load generator | Seeded Poisson or bursty schedule; records intended start, latency and outcome per request. | `load.hpp` |
| Nemesis | A TCP proxy per link (drop, delay, partition), kill/restart, an injected clock (not built yet); seeded schedule, every action logged. | `proxy.hpp`, `cluster.hpp`, `nemesis.hpp` |
| History recorder | `invoke` / `ok` / `fail` / `info` per operation; an `info` (unknown outcome) op may or may not have happened. | `client.hpp` |
| Report | One markdown file per run: config, seed, schedule, latency table, verdict, first failing history. | `run.cpp` |

## 5. Why this matters for a principal engineer

At principal level you are rarely asked whether you know an algorithm. You are asked whether
you can be trusted with a system that holds other people's data and money: whether you state
the promise precisely, test it under the failures that actually happen, notice when the
measurement is lying, and decide what to give up. These projects are practice for exactly that.
In an interview, walk through one end to end: the SLO and why that number, the correctness
property and the checker, the nemesis schedule, the worst bug the checker found and what it
taught you, the knee of the load curve and what bounds it, and what you would change for 100x.
Have that story ready for every project in this folder; it is worth more than any number of
memorized architectures.
