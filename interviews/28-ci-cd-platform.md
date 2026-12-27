# Design a CI/CD build system (GitHub Actions-like)

> **Asked at:** GitHub/Microsoft, GitLab, Google, Meta, Uber, Stripe, Databricks, Atlassian, CircleCI-like companies · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`messaging`](../messaging/), [`architecture`](../architecture/), [`blob_storage`](../blob_storage/), [`consensus`](../consensus/) (leases and fencing), [`reliability`](../reliability/), [`networking`](../networking/), [`observability`](../observability/), [`estimation`](../estimation/)
> **Prerequisite reading:** [`messaging`](../messaging/) sections 3 and 12 (visibility timeouts, outbox), [`consensus`](../consensus/) `lock.hpp` (leases with fencing tokens), [`architecture`](../architecture/) sections 7 and 10 (durable workflows, cells), [`blob_storage`](../blob_storage/) section 8 (content addressing)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A CI/CD platform is a **multi-tenant job scheduler that runs untrusted code with secrets nearby**.
Candidates draw "webhook → queue → workers" and stop. The hard parts are: dispatching each job
to exactly one runner and surviving runner loss; fairness between a monorepo and a million small
repos; starting a fresh isolated machine in seconds; streaming a million live logs; caches that
are fast but cannot be poisoned; and deployments that never run twice.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: hosted vs self-hosted runners, CI only or CD, tenancy, isolation, scale | You see "untrusted code + secrets + multi-tenant" |
| 5–10 | Estimates: jobs/s, concurrent VMs (Little's law), warm pool size, logs, artifacts, cache traffic | Compute and cache bandwidth dominate |
| 10–15 | APIs: triggers, runner protocol (acquire, heartbeat, complete), cache; data model | Leases, idempotent run creation |
| 15–25 | High-level design: event → trigger → run DAG → queues → dispatcher → runners → logs/artifacts | Control plane vs execution plane |
| 25–40 | Deep dives: dispatch with leases, fairness and warm pools, isolation, live logs, caches | Numbers and failure semantics |
| 40–45 | Security (supply chain), reliability, cost, evolution | Principal signal: blast radius, cost levers |

---

## 1. Clarify the problem

**Ask:** *Hosted runners, customer runners, or both?* (Both: hosted means running untrusted code on
your machines.) *CD too?* (Yes: deploys must not run twice.) *Isolation?* (No job ever sees
another tenant's code, secrets or cache.) *Fairness?* (Small repos and huge monorepos share a fleet.)

**Functional requirements**

1. Trigger workflows (YAML in the repo, evaluated at the triggering commit) on push, pull
   request, cron, manual dispatch and API calls.
2. A workflow is a DAG of jobs (`needs:`) with matrix expansion; each job runs on a runner
   matching its labels (`runs-on: ubuntu-latest`, `[self-hosted, gpu]`).
3. Live logs, re-run, cancel, status checks on pull requests; artifacts and dependency caches.
4. Secrets, short-lived cloud credentials (OIDC), environments with approvals and concurrency
   control for deployments.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Queue time (job ready → running) on hosted runners | p95 < 30 s, p50 < 5 s | Developers wait on it many times a day |
| No lost triggers | Every accepted event creates its runs exactly once | A missing CI run lets broken code merge |
| Execution semantics | Each job attempt runs on exactly one runner; deploy jobs never run twice concurrently | Double deploys and duplicate releases are incidents |
| Isolation | Fresh VM per hosted job; no cross-tenant data | Untrusted code |
| Live logs | Visible within 2 s of being printed | Debugging |
| Control plane availability | 99.95%; running jobs continue if the UI is down | Execution must degrade gracefully |
| Retention | Logs and artifacts 90 days (configurable) | Debugging and audit |

**Reading the targets:** p95 < 30 s, p50 < 5 s means that 95 of every 100 jobs start within 30 s and
half of them within 5 s. 99.95% availability allows about 22 minutes of failure in 30 days.

**Out of scope:** the build tools themselves (compilers, Bazel internals), code review, the
container registry, a marketplace of actions (mention supply-chain risk).

---

## 2. Back-of-the-envelope estimates

Assumptions: 20M workflow runs/day, 4 jobs per run on average, average job 6 minutes including
setup, 80% of jobs on hosted 2-vCPU Linux VMs, 20% on self-hosted runners (dispatch only);
weekday working-hours peak 3x average.

**Jobs and concurrency**

- Jobs: 20M × 4 = **80M jobs/day** ÷ 86,400 = **926 job starts/s**; peak 3x ≈ **2,800/s**.
- Concurrent jobs (Little's law, $L = \lambda W$: number running = starts per second × seconds each
  one runs): 926 × 360 s = **333k** average; 2,800 × 360 ≈ **1.0M** at peak.
- Hosted VMs: 80% → 267k average, 800k peak; × 2 vCPU = **530k vCPUs average, 1.6M at peak**.
- Job-minutes: 80M × 6 = 480M minutes/day: compute is the bill.

**Warm pool** (assumption: provisioning a fresh VM from scratch takes ~45 s)

- Hosted arrival rate at peak: 2,800 × 0.8 = 2,240 jobs/s. To keep queue time near zero, ready
  VMs must cover arrivals during one replenishment cycle: 2,240/s × 45 s ≈ **100k idle VMs** at
  peak, split across (OS, size, region) pools. With microVM snapshot restore in ~1–2 s, the same
  rule gives ~2,240 × 2 ≈ **4,500**: boot time drives the idle bill (deep dive 6.2).

**Triggers and the control plane**

- Events: ~40M events/day (pushes, PR updates, comments) ≈ 460/s; cron adds spikes: if 2M
  scheduled workflows say `0 * * * *`, the top of the hour is 2M runs in seconds.
- State writes: ~30 per job (job and step transitions) × 80M = 2.4B/day ≈ **28k writes/s**, 83k
  at peak: sharded, not one database.

**Logs, artifacts, caches**

- Logs: 1 MB per job × 80M = 80 TB/day raw, ~16 TB/day compressed 5x; 90 days ≈ **1.4 PB**.
- Live log appends: 1M running jobs flushing every second = **1M appends/s** at peak.
- Artifacts: 30% of runs upload 200 MB → 20M × 0.3 × 200 MB = 1.2 PB/day; 90 days ≈ **108 PB**.
- Cache restores: half of all jobs restore 500 MB → 80M × 0.5 × 0.5 GB = 20 PB/day ≈
  20 × 10¹⁵ × 8 ÷ 86,400 ≈ **1.85 Tbit/s** average, ~5.5 Tbit/s at peak. Stored caches: 5M active
  repos × ~2 GB ≈ **10 PB**.

**So what**

1. Compute (~530k vCPUs average) is the dominant cost; every cache hit, cancelled superseded run
   and skipped test is money, and VM boot time sets the size of an idle warm pool.
2. Cache traffic (Tbit/s) must stay inside the region and close to the runners; across regions
   it would cost nearly as much as the compute (≈ \$12M vs \$15.5M a month, section 11).
3. 1M log appends/s and 83k state writes/s rule out "write everything to the SQL database".
4. Cron at :00 is a self-inflicted thundering herd: spread it.

---

## 3. API design

**Public API** (shapes modelled on GitHub's REST API):

```http
POST /repos/acme/web/actions/workflows/deploy.yml/dispatches
{ "ref": "main", "inputs": { "environment": "staging" } }
204 No Content

GET /repos/acme/web/actions/runs/88123
200 { "id": 88123, "status": "in_progress", "head_sha": "9fceb02", "event": "push",
      "jobs_url": ".../runs/88123/jobs", "created_at": "2026-11-18T12:00:03Z" }

POST /repos/acme/web/actions/runs/88123/cancel            -> 202
POST /repos/acme/web/actions/runs/88123/rerun-failed-jobs -> 201
GET  /repos/acme/web/actions/jobs/551/logs?follow=true    -> text/event-stream
```

**Runner protocol** (internal; runners only make outbound HTTPS calls, so self-hosted runners
need no inbound ports):

```http
POST /runner/v1/jobs:acquire          (long poll, up to 50 s)
{ "runner_id": "r_77", "session_id": "s_19", "labels": ["ubuntu-24.04", "x64", "2-core"] }

200 { "job_id": 551, "attempt": 1, "lease_id": "l_3f9", "fencing_token": 1042,
      "lease_ttl_s": 120, "spec": { "steps": [...], "env": {...}, "container": null },
      "job_token": "<short-lived JWT scoped to repo acme/web, this run>",
      "oidc_url": "https://token.actions.example/oidc", "secrets_ref": "sec_551" }
204 (no job; poll again)

POST /runner/v1/jobs/551/heartbeat  { "lease_id": "l_3f9" }   -> { "cancel_requested": false }
POST /runner/v1/jobs/551/logs       { "lease_id": "l_3f9", "seq": 17, "lines": ["..."] }
POST /runner/v1/jobs/551/complete   { "lease_id": "l_3f9", "fencing_token": 1042,
                                      "conclusion": "success", "outputs": {"version": "1.4.2"} }
409 { "error": "lease_lost" }       # the job was reassigned; this runner must stop
```

**Cache API:** `GET /cache?keys=npm-linux-8f3a..,npm-linux-&version=v3&scope=refs/heads/feature-x`
returns a presigned regional URL for the first key or prefix that matches; `POST /cache/reserve`
returns an upload URL, or `409` if the key already exists (entries are immutable).

Rate limits: per-org concurrency caps and API token buckets ([`reliability`](../reliability/));
invalid workflow YAML produces a visible failed run with annotations, never silence.

---

## 4. Data model and storage choice

```sql
CREATE TABLE runs (                         -- sharded by repo_id
  run_id BIGINT PRIMARY KEY, repo_id BIGINT NOT NULL, workflow_path VARCHAR(255),
  workflow_sha CHAR(40), event VARCHAR(32), event_id VARCHAR(64), head_sha CHAR(40),
  ref VARCHAR(255), actor_id BIGINT, status VARCHAR(16), conclusion VARCHAR(16),
  concurrency_group VARCHAR(255), created_at TIMESTAMP,
  UNIQUE (repo_id, event_id, workflow_path)            -- idempotent run creation
);
CREATE TABLE jobs (                         -- same shard as its run
  run_id BIGINT, job_key VARCHAR(255), attempt INT, job_id BIGINT UNIQUE,
  needs JSON, matrix JSON, runs_on JSON, environment VARCHAR(64),
  status ENUM('waiting','queued','in_progress','completed'), conclusion VARCHAR(16),
  runner_id VARCHAR(64), lease_id VARCHAR(32), lease_expires_at TIMESTAMP, fencing_token BIGINT,
  queued_at TIMESTAMP, started_at TIMESTAMP, completed_at TIMESTAMP,
  PRIMARY KEY (run_id, job_key, attempt)
);
CREATE TABLE cache_entries (
  repo_id BIGINT, scope_ref VARCHAR(255), cache_key VARCHAR(512), version VARCHAR(64),
  blob_key VARCHAR(256), size BIGINT, created_at TIMESTAMP, last_access TIMESTAMP,
  PRIMARY KEY (repo_id, scope_ref, cache_key, version)  -- keys are immutable once written
);
CREATE TABLE environments (
  repo_id BIGINT, name VARCHAR(64), protection JSON,      -- reviewers, wait timer, branches
  lock_run_id BIGINT, lock_token BIGINT, PRIMARY KEY (repo_id, name)
);
```

```text
runners        runner_id -> scope (org|repo), labels, kind (hosted|self), session, last_heartbeat
job queues     per (label set, region): priority queue of (job_id, org_id, enqueued_at)
log chunks     hot store: (job_id, seq) -> lines (24 h); final: blob logs/{job_id}.txt.gz
artifacts      artifact_id -> run_id, name, sha256, blob_key, size, expires_at
secrets        (scope, name) -> ciphertext, kms_key_id   (decrypted only for a leased job)
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Create run from event (idempotent) | ~700/s (231 runs/s x 3); cron spikes far higher | `(repo_id, event_id, workflow_path)` | Sharded SQL |
| Job state transitions | 83k/s | `(run_id, job_key, attempt)` | Sharded SQL, by `repo_id` |
| Acquire next job for labels | 2,800/s | queue per (labels, region) | In-memory queue service backed by the DB |
| Heartbeats | 1M runners ÷ 30 s = 33k/s | `job_id` | Lease table / in-memory with WAL |
| Log append / tail | 1M/s / ~50k viewers | `(job_id, seq)` | Log service (memory + blob) |
| Cache lookup | ~1,400/s (half of 2,800 job starts) | `(repo_id, scope_ref, key prefix)` | SQL index + blob |
| Run history for a repo | UI | `(repo_id, created_at)` | Secondary index |

Sharding by `repo_id` keeps a run, its jobs and its DAG transitions in one shard (one local
transaction per transition). Queues are separate: they are keyed by what a runner can execute,
not by who owns the job.

---

## 5. High-level design

```mermaid
flowchart LR
    Git["Git service"] -->|"outbox"| Events["Event log<br/>push, PR, dispatch"]
    Cron["Cron scheduler<br/>jittered"] --> Events
    Events --> Trigger["Trigger service<br/>parse YAML at SHA"]
    Trigger --> RunDB["Runs and jobs DB<br/>sharded by repo"]
    RunDB --> Orch["Run orchestrator<br/>DAG transitions"]
    Orch --> Queues["Job queues<br/>per labels and region"]
    Queues --> Disp["Dispatcher<br/>fair share, leases"]
    Disp -->|"acquire, long poll"| Hosted["Hosted runners<br/>fresh microVM per job"]
    Disp -->|"acquire, long poll"| Self["Self-hosted runners<br/>customer network"]
    Pool["Pool manager<br/>warm VMs per label"] --> Hosted
    Hosted --> LogSvc["Live log service"]
    Hosted --> Cache["Cache and artifact API"]
    Hosted --> Tokens["Secrets and OIDC<br/>token service"]
    Cache --> Blob["Regional blob store"]
    LogSvc --> Blob
    Orch --> Checks["Checks and status<br/>on pull requests"]
    UI["Web UI and API"] --> RunDB
    UI -->|"tail logs"| LogSvc
```

- **Trigger service** consumes events (the git service writes them through a transactional outbox,
  [`messaging`](../messaging/) section 12, so a push is never lost), reads workflow files at the
  commit, evaluates `on:` filters, expands matrices, and inserts runs and jobs. The unique key
  `(repo_id, event_id, workflow_path)` makes redelivered events harmless.
- **Run orchestrator** is a state machine per run: when a job completes, it evaluates dependents
  in the same transaction and enqueues the ready ones. It is the durable-execution pattern of
  [`architecture`](../architecture/) section 7, implemented as rows plus an outbox.
- **Dispatcher** matches queued jobs to runners asking for work, applies fair share, and grants a
  lease with a fencing token.
- **Pool manager** keeps warm, pre-booted VMs per label set and region, sized by Little's law.
- **Runners** execute steps, heartbeat, stream logs, fetch caches and secrets with the job-scoped
  token, and report completion.

**Critical path: push to green check**

```mermaid
sequenceDiagram
    participant G as Git service
    participant T as Trigger
    participant D as Runs DB
    participant Q as Dispatcher
    participant R as Runner VM
    participant L as Log service
    participant C as Checks
    G->>T: push event via outbox, event_id e91
    T->>T: read workflow YAML at head SHA, expand matrix
    T->>D: insert run and jobs, unique on repo, event, workflow
    D-->>C: check suite queued
    D->>Q: enqueue ready jobs
    R->>Q: acquire, labels ubuntu x64 2-core
    Q->>D: job queued to in_progress, lease l_3f9, fencing 1042
    Q-->>R: job spec, job token, lease
    loop every step
        R->>L: append log lines, seq n
        R->>Q: heartbeat every 30 s
    end
    R->>Q: complete with lease and fencing token
    Q->>D: mark job success if token current, enqueue dependents
    D-->>C: all jobs done, check success
```

Queue time budget (p95 < 30 s): event to run creation ~1 s; enqueue ~100 ms; a warm runner is
already long-polling, so acquire returns in milliseconds; the VM then needs the repo checkout and
cache restore (seconds, which is why caches must be regional).

---

## 6. Deep dives

### 6.1 Dispatching each job to exactly one runner

Runners crash, VMs get reclaimed, networks partition. A job must not be lost, and must not run on
two runners at once with both reporting results.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Push to a chosen runner | Scheduler opens a connection to a runner and sends the job | Central placement decisions | Needs inbound access to runners (impossible for self-hosted behind NAT); must track runner liveness | Internal fleets only |
| Runner pulls from a queue (visibility timeout) | Runner receives a message, deletes it on completion | Simple, SQS-like ([`messaging`](../messaging/) `work_queue.hpp`) | Duplicate execution after a timeout; job semantics live in the queue | Stateless tasks |
| Runner long-polls a dispatcher; DB lease with fencing token | Acquire = conditional update `queued → in_progress` with lease expiry and token; heartbeats extend it | Works through NAT; exactly one current holder; stale holders rejected | Lease tuning; the DB is on the hot path | **Default** |

**Choice:** long-poll acquire with a lease and a fencing token (the `LockService` of
[`consensus`](../consensus/) `lock.hpp`). The acquire is one conditional update:
`UPDATE jobs SET status='in_progress', runner_id=?, lease_id=?, fencing_token=fencing_token+1,
lease_expires_at=now()+120s WHERE job_id=? AND status='queued'`. Heartbeats every 30 s extend
the lease; a reaper re-queues jobs whose lease expired (attempt + 1). A runner that was paused
(GC, network partition) and comes back presents an old token: `complete` returns `409
lease_lost`, the result is discarded, and the runner kills its job. Without fencing, the check
in `lock.hpp` shows exactly this lost-update interleaving.

**Semantics you must state:** CI jobs are *at-least-once* (a re-queued test job may have partially
run); that is fine for builds and tests. **Deploy jobs are never auto-retried** after they
started: an expired lease marks them `failed (runner lost)` and a human or the pipeline decides.
Environment locks (`concurrency: production`) are a lease with a fencing token too, and the
deploy target should check the token (or a deployment ID) so a zombie deploy cannot overwrite a
newer one.

### 6.2 Fairness, warm pools and capacity

A monorepo that fans out 2,000 jobs on every push shares the fleet with a million repos that run
4 jobs.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Global FIFO | One queue per label set | Simple | One tenant's burst delays everyone | Single-tenant |
| Per-org concurrency caps | Max N running jobs per org by plan | Bounds any tenant's share | Idle capacity unused when others are quiet | Always, as a backstop |
| Fair share (deficit round robin over orgs) | In every round each org gets the same credit (times the weight of its plan), pays for its jobs with it and keeps what is left (the "deficit") | Small tenants wait little even under bursts | Per-org state in the dispatcher | **Default within caps** |
| Priority lanes | Deploys and re-runs ahead of PR builds | Protects critical paths | Starvation of low lanes without aging | For CD and urgent re-runs |

**Choice:** caps + weighted fair share + a small priority lane for deployments, with aging. Large
customers who need more get dedicated pools (larger runners, their own capacity: a cell,
[`architecture`](../architecture/) section 10).

**Warm pools by Little's law.** A pool must hold enough ready VMs to cover arrivals while new ones
boot: $N_{\text{warm}} \approx \lambda \times T_{\text{boot}}$ plus safety stock for bursts. With
45 s boots at 2,240 jobs/s: ~100k idle VMs; with 2 s microVM snapshot restores: ~4,500. Held at
peak stock all month at an assumed \$0.04/vCPU-hour: 100k × 2 vCPU × \$0.04 × 730 h ≈
**\$5.8M/month** vs ~\$0.3M.
Fragmentation multiplies it: every distinct (image, size, arch, region) pool needs its own stock,
so offer few runner images and let jobs install the rest from cache. Forecast pools per hour of
week (the weekday-morning ramp is predictable, [`principal`](../principal/) `capacity.hpp`), and
**jitter cron**: spread `0 * * * *` across the hour by hashing the repo ID (GitHub's own
documentation warns that scheduled workflows at the top of the hour can be delayed under load).

### 6.3 Isolation: running untrusted code next to secrets

Pull requests from forks run code anyone wrote. Jobs hold secrets and cloud credentials.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Containers on shared hosts | Many jobs per VM, namespaces + cgroups | Dense, fast start | Shared kernel: one escape exposes every co-tenant | Same-tenant jobs only |
| Fresh VM per job | Boot a VM, run one job, destroy it | Hardware virtualization boundary, clean state | Slow boot (tens of seconds), big warm pools | **Hosted default** |
| MicroVM per job (Firecracker-style) | Minimal VMM, snapshot restore | VM isolation with ~second starts, dense | Device model limits (GPUs, nested virt) | Hosted, where workloads fit |
| Persistent self-hosted runners | Customer machines reused across jobs | Customer hardware and network access | State leaks between jobs; dangerous for public repos | Private repos, ephemeral mode preferred |

**Choice:** one fresh VM or microVM per hosted job, destroyed afterwards; no job ever runs on a
machine that ran another tenant's job. Additional rules: secrets are not given to workflows
triggered from forks; jobs get a **job-scoped token** (repo, run, permissions declared in the
workflow, expiring with the job) instead of long-lived credentials; deployments use **OIDC
federation** (the cloud trusts a signed token naming repo, branch and environment) so no cloud
keys are stored at all; egress from hosted runners is monitored for crypto-mining and abuse.

### 6.4 Live logs at one million appends per second

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Rows in the SQL database | One insert per chunk | Easy queries | 1M inserts/s, huge tables, deletes after 90 days | Never at scale |
| A topic per job on a log broker | Runner produces, viewers consume | Ordered, replayable | Millions of short-lived topics/partitions break brokers | Few, long jobs |
| Log service sharded by `job_id` + blob finalization | In-memory append buffers per job (replicated or WAL-backed), viewers tail via SSE, flush 1–4 MB chunks to blob storage, compact into one object at job end | Matches the access pattern: hot tail, cold archive | A service to build and operate | **Default** |

**Choice:** the sharded log service. Runners send `(job_id, seq, lines)`; `seq` makes retries
idempotent and lets the service detect gaps. Viewers tail over SSE ([`networking`](../networking/)
section 13) from the shard holding the job; fan-out is small (a few viewers per job). At job end
the chunks are compacted into one compressed object (`logs/{job_id}.txt.gz`, ~16 TB/day total)
and the UI reads it with range requests. Secret masking runs in the runner *before* lines leave
the VM (mask registered secret values and their common encodings), with a second scan
server-side; it is best-effort, so never print secrets.

### 6.5 Caches and artifacts

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| No cache | Download dependencies every job | Simple, reproducible | Minutes and registry egress per job | Tiny projects |
| Key-value dependency cache | `key` = hash of lockfile; `restore-keys` prefix fallback; immutable once written | Simple, big wins for package managers | Coarse: one byte of lockfile change = full rebuild of the entry | **Default for CI** |
| Content-addressed remote build cache (Bazel-style) | Each action's output stored under the hash of its inputs | Fine-grained; reuses work across branches and developers | Requires hermetic builds | Monorepos |
| Remote execution | Actions run on a shared farm keyed by input hash | Massive parallelism, caching built in | Big investment; hermeticity required | Very large codebases |

**Choice:** a key-value cache for everyone, content-addressed caching for monorepos that can
use it. Both are content addressing from [`blob_storage`](../blob_storage/) section 8. The details:

- **Scoping defeats cache poisoning.** Entries are written under the branch that produced them;
  a job reads its own branch's and the base branch's entries, never a sibling's, so a malicious
  pull request can poison only its own branch.
- **Immutability.** A written key is never overwritten; readers never see a swapped entry.
- **Locality.** 1.85 Tbit/s of restores must stay in the runner's region; replicate hot entries
  per region on first miss.
- **Eviction.** A per-repository cap with eviction of entries unused for a week (GitHub documents
  a similar policy: historically 10 GB per repository, 7 days unused).
- **Artifacts** are content-addressed (SHA-256), uploaded in parallel parts via presigned URLs and
  expired by lifecycle rules.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x jobs | Dispatcher DB hot path, warm pools, cloud quota per region | Shard queues by (labels, region); runner cells per region; microVM snapshots; multi-cloud capacity |
| Monorepo customers | 2,000-job fan-outs, flaky tests | Dedicated pools, test sharding, predictive test selection, merge queues |
| GPUs, macOS, global customers | Scarce hardware; residency | Separate pools with reservations; regional execution planes with residency-pinned cells |

**Merge queues.** At high merge rates two green PRs can break `main` together; a merge queue tests
each PR on top of the predicted future `main`, speculatively and in parallel (Uber's SubmitQueue).

**Multi-region.** The control plane (runs DB, orchestrator) can be single-region with a warm
standby; execution planes (runners, caches, logs) are per region and keep running jobs alive if
the control plane blips: runners buffer logs and completions and retry (static stability).

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Runner VM dies mid-job | Missed heartbeats, lease expiry | Re-queue (attempt + 1) for CI jobs; deploys marked failed | Job restarts; deploys need a decision |
| Zombie runner returns after partition | Stale fencing token | `409 lease_lost`, results discarded | None |
| Event consumer lag / trigger service down | Consumer lag, event age | Events durable in the log; catch up; idempotent run creation | Runs start late, none lost |
| Cron thundering herd | Queue age at :00 | Hash-based jitter, admission per org | Smoother queue times |
| Cloud capacity shortage in a region | Pool refill failures | Fail over pools to other regions/clouds; shed lowest-priority lanes | Longer queue times |
| Bad runner image release | Canary job failure rate by image version | Roll images by percentage; pin previous image | Few jobs affected |
| Log service shard loss | Health checks | Runners retry with `seq`; replica takes over; archived chunks safe | Live view gap |
| Blob store / cache outage | Error rates | Jobs run without cache (slower), artifacts upload retried | Slower jobs |
| Control plane DB failover | Replica health | Runners buffer and retry; reaper pauses during failover to avoid mass re-queues | Status updates delayed |

The reaper's pause matters: if the control plane is down for 3 minutes and the lease TTL is 2
minutes, a naive reaper would expire and re-run every job in the fleet the moment it recovers, a
self-inflicted retry storm ([`reliability`](../reliability/) section 7). Leases should be judged
on heartbeats the control plane *could* receive.

---

## 9. Security, privacy and abuse

CI/CD systems are a favourite supply-chain target: they hold secrets and produce the artifacts
everyone trusts.

- **Secrets:** KMS-encrypted, decrypted only for a leased job in the right environment, never
  sent to fork-triggered runs, masked in logs; prefer OIDC federation to stored cloud keys.
- **Privileged triggers:** workflows running with write tokens on events from forks (GitHub's
  `pull_request_target`) must not execute the fork's code (GitHub Security Lab's "pwn requests").
- **Third-party actions:** pin by commit SHA; a compromised action or uploader script exfiltrates
  every secret it can read (Codecov Bash Uploader, 2021; tj-actions/changed-files, 2025).
- **Provenance:** sign artifacts with the workflow, commit and runner that built them (SLSA), so a
  tampered build system (the SolarWinds lesson) is detectable.
- **Abuse:** free minutes attract crypto-miners: per-account limits, CPU/egress anomaly detection.
- **Platform compromise:** CircleCI's January 2023 incident ended with customers rotating all
  stored secrets, the strongest argument for short-lived, federated credentials.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Queue time, hosted runners (ready → running) | p95 < 30 s, p50 < 5 s |
| Trigger latency (push → run created) | p99 < 10 s |
| Job infrastructure failure rate (runner lost, setup failures) | < 0.1% of jobs |
| Log freshness (printed → visible) | p95 < 2 s |
| Lost runs (events without runs, from reconciliation) | 0 |

Dashboards: queue time by label set, region and org size (fairness); warm pool depth vs arrival
rate; boot time by image; lease expiries per minute (a spike means a network or control-plane
problem, not bad jobs); cache hit ratio by region; cost per job-minute. Reconcile events against
runs daily, and separate infrastructure failures from user failures everywhere: a red build
caused by the platform is your SLO, a failing test is not.

---

## 11. Cost

Prices are labelled assumptions.

| Item | Arithmetic | Monthly |
|---|---|---|
| Hosted compute | 530k vCPU average × assumed \$0.04/vCPU-hour × 730 h | ≈ \$15.5M |
| Warm pool (45 s boots, peak stock ~100k VMs, ~1/3 of it average) | 33k × 2 vCPU × \$0.04 × 730 | ≈ \$1.9M |
| Artifacts | 108 PB × assumed \$0.02/GB-month | ≈ \$2.2M |
| Logs | 1.4 PB × \$0.02/GB-month | ≈ \$0.03M |
| Caches | ~10 PB × \$0.023/GB-month | ≈ \$0.23M |
| Cache restores if cross-region at an assumed \$0.02/GB | 20 PB/day × 30 = 6 × 10⁸ GB × \$0.02 | ≈ \$12M (avoid!) |
| Control plane, log service, dispatchers | Hundreds of servers | ≈ \$1M |

Compute (runners plus the warm pool, \$17.4M of ~\$21M) is over 80% of the bill once cache traffic stays in-region. Levers: (1) **don't run
redundant work**: cancel superseded runs on new pushes, path filters, test selection; (2)
**caching**: each minute saved per hosted job is 64M × 1 min × 2 vCPU ÷ 60 = 2.1M vCPU-hours/day
× \$0.04 ≈ **\$2.6M/month**; (3) **fast boots** shrink the warm pool; (4) **commitments** for the base load
and cheaper arm64 runners; (5) **retention**: most of the 108 PB of artifacts is never downloaded;
default PR builds to 30 days.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Webhook → queue → workers run YAML | Hosted + self-hosted, DAGs, logs, caches, CD semantics | Frames it as a multi-tenant scheduler running untrusted code beside secrets; separates CI (at-least-once OK) from CD (never twice) |
| Data & storage | Jobs table, logs in DB | Sharded runs DB, idempotent run creation, log service + blob, CAS artifacts | Branch-scoped immutable caches as a security boundary; retention as the main storage lever |
| Scaling | Autoscale workers | Little's-law warm pools, queues per label/region, fair share | Boot time as the cost driver of idle capacity; cron jitter; cells for big tenants |
| Failure handling | Retry failed jobs | Leases, heartbeats, fencing tokens, reaper | Control-plane outage without mass re-queues; static stability of runners; deploy jobs never auto-retried |
| Cost / operability | "Use spot instances" | Computes vCPU cost, warm pool overhead | Cost per job-minute as a product metric; cancel superseded runs; in-region cache traffic or a \$12M surprise |
| Evolution | Adds runner types as asked | Larger runners, GPUs | Merge queues, test selection, remote execution, provenance (SLSA); regional execution planes |

**Principal-only insights**

- **CI and CD have different delivery semantics.** Builds and tests are at-least-once and
  idempotent enough; deployments must be at-most-once per lease with fencing at the target. Saying
  this out loud is the clearest staff+ signal in this interview.
- **Boot time is a cost line, not just a latency number.** Idle warm capacity = arrival rate × boot
  time; going from 45 s VMs to 2 s microVM restores is worth millions a month, more than most
  scheduler optimizations.
- **The cache is part of the security boundary.** Branch scoping and immutability stop a pull
  request from poisoning `main`'s builds; a "faster" shared cache is a supply-chain hole.
- **The control plane must be able to fail without killing the execution plane.** Runners keep
  working, buffer results and retry; the reaper must not turn a 3-minute control-plane outage into
  a fleet-wide re-run.
- **Do not build** your own VMM, build tool or package registry; do build dispatch, fairness,
  isolation policy and the trust chain (tokens, OIDC, provenance), because that is the product.
- **Warm-pool depth is a newsvendor decision priced in engineer time.** Price both errors over the
  same unit, one 45 s replenishment cycle. Underage: a job that misses the pool makes someone wait a
  45 s boot, ~\$1.25 at \$100/hour of engineer time. Overage: one VM idle for that cycle costs
  \$0.08/hour × 45/3,600 h ≈ **\$0.001**. Add a VM as long as (chance that it is needed) × \$1.25 is
  more than (chance that it is not) × \$0.001. The two are equal when it is needed about 0.1% of the
  time. So the critical ratio $1.25 / (1.25 + 0.001) \approx 0.999$ says to stock for roughly the
  **99.9th percentile** of arrivals per cycle, not the average or a "comfortable" 94%: idle capacity
  is about 1,000x cheaper than a blocked developer. If jobs arrived independently, that would be
  only 1% above the average: $100{,}800 + 3.1 \times \sqrt{100{,}800} \approx 101{,}800$ VMs. Real
  arrivals come in bursts (one push can start 2,000 jobs), so read the percentile from measured
  arrivals; the bursts decide the safety stock. That is why the cost lever is faster boots (a
  shorter cycle shrinks both the stock and the variance it must cover), not a thinner pool.

---

## 13. Common mistakes and red flags

- Completions accepted without leases or fencing: duplicate or zombie results; auto-retried deploys.
- Different tenants' containers on one kernel; runners reused across jobs.
- Secrets available to fork pull requests; long-lived cloud keys stored as secrets.
- Logs written row by row into the main database; one global FIFO queue.
- Cache entries writable by any branch, or overwritten in place.
- Ignoring the cron top-of-hour spike and VM boot time in queue-time estimates.
- No reconciliation between events and runs ("why didn't CI run on my PR?").

---

## 14. Follow-up questions

1. How do self-hosted runners behind a corporate firewall get jobs?
   <details><summary>Answer</summary>

   They open outbound HTTPS long polls to the dispatcher (`jobs:acquire`), so no inbound ports
   are needed. They authenticate with a registration credential exchanged for a session; jobs come
   with short-lived job tokens. Recommend ephemeral mode (one job per runner, then re-register)
   so state does not leak between jobs, and never attach persistent self-hosted runners to public
   repositories.

   </details>

2. A runner is partitioned for 5 minutes, then comes back and reports success. What happens?
   <details><summary>Answer</summary>

   Its lease expired after 2 minutes; the reaper re-queued the job with attempt 2 and a higher
   fencing token, and another runner took it. The zombie's `complete` carries the old token and
   gets `409 lease_lost`; its result is discarded and it kills the job. If the job was a deploy, it
   was never re-queued, and the deploy target rejects the stale deployment ID.

   </details>

3. How do you implement `concurrency: production` with `cancel-in-progress`?
   <details><summary>Answer</summary>

   The environment row is a lock: `lock_run_id` plus a fencing `lock_token`, acquired by
   conditional update when the job becomes ready. A newer run in the same group either waits (a
   queue of length one: newer replaces older pending runs) or, with `cancel-in-progress`, sends a
   cancel to the holder and takes the lock after the holder finishes or its lease expires.

   </details>

4. How do you make a monorepo's 2,000-job pipeline fast?
   <details><summary>Answer</summary>

   Avoid work first: content-addressed build caching and remote execution (only changed targets
   rebuild), predictive test selection (Meta published one approach), test sharding by historical
   duration, and a dedicated runner pool sized for the fan-out. Then make the merge path safe at
   high rates with a merge queue.

   </details>

5. Developers say "CI didn't run on my push." How do you make sure that never happens silently?
   <details><summary>Answer</summary>

   Events go from git to the event log through an outbox, run creation is idempotent, and a
   reconciliation job compares events with created runs (or explicit "skipped by filter" records)
   and re-drives gaps. Invalid YAML produces a visible failed run, not nothing.

   </details>

6. How do you prevent cache poisoning from a pull request?
   <details><summary>Answer</summary>

   Scope writes to the branch (ref) that produced them; reads allowed from the current branch and
   the base branch only; entries immutable once written; keys include the lockfile hash. A
   malicious PR can then only poison its own branch. For release builds, disable cache restore or
   use only caches produced by protected branches.

   </details>

7. How do you roll out a new runner image safely?
   <details><summary>Answer</summary>

   Images are versioned; the pool manager serves a small percentage of jobs from the new image and
   compares infrastructure-failure and job-failure rates by image version against the old one,
   with automatic rollback. Pin images for customers who need reproducibility; announce label
   changes (`ubuntu-latest` moving) well in advance.

   </details>

8. The control plane database fails over and is unavailable for 3 minutes. What do runners see?
   <details><summary>Answer</summary>

   Heartbeats, log flushes and completions fail; runners keep executing, buffer logs and results
   locally, and retry with backoff and jitter. The reaper is suspended while the control plane is
   unhealthy, so leases are not expired for heartbeats nobody could receive; after recovery, the
   buffered completions arrive with valid tokens.

   </details>

9. How would you give jobs cloud credentials without storing secrets?
   <details><summary>Answer</summary>

   OIDC federation: the platform issues a signed JWT per job with claims (repo, ref, workflow,
   environment, run ID); the cloud's identity provider trusts the platform's issuer and maps
   claims to a role with conditions (only `main` deploying to production). Tokens live minutes,
   nothing long-lived is stored, and a leaked token is useless soon after.

   </details>

### Variants to practice

1. **macOS and GPU runners grow to 30% of job-minutes; Mac hosts must be Apple hardware allocated for at least 24 hours, and GPUs take months to procure.**

   <details><summary>What changes</summary>

   The warm-pool rule of 6.2, $N_{\text{warm}} \approx \lambda \times T_{\text{boot}}$, assumes you
   can rent and release VMs by the second; with fixed fleets, queue time is set by utilization
   instead, and waits explode as utilization approaches 100% ([`estimation`](../estimation/) on
   queueing). The decision that flips is capacity management: plan these pools months ahead at a
   utilization that holds the 30 s p95 (well below 100%), sell guaranteed concurrency as
   reservations, and fill idle capacity with preemptible low-priority jobs instead of fair share
   over an elastic pool. Isolation gets expensive: the macOS licence allows at most two virtual
   machines per Mac, so a fresh VM per job means two concurrent jobs per host, and the reimage or
   snapshot restore between jobs adds to every job's service time. Cancelling superseded runs and
   test selection save scarce hardware, not just money, on these pools.

   </details>

2. **Regulated customers require SLSA Build Level 3: provenance for every artifact that the tenant's own workflow cannot forge, from hermetic, isolated builds.**

   <details><summary>What changes</summary>

   In the base design provenance is just another step in a job (section 9), and the job runs
   untrusted code, so it could sign anything. The decision that flips is who signs: the platform
   generates and signs provenance in the control plane from what it observed (repo, commit,
   workflow, runner image, input digests), with a signing key no user step can reach, and the runner
   only reports digests. Builds must not be influenced by other runs: network egress is denied
   except to a pinned, proxied dependency mirror, and the branch-scoped key-value cache of 6.5
   becomes a tampering channel, so only content-addressed entries keyed by input digests are
   allowed. Fork and privileged-trigger rules from section 9 become hard platform policy, and
   verification moves to the consumer: a deploy job admits only artifacts whose provenance names the
   expected repository, branch and builder ([`security`](../security/),
   [`blob_storage`](../blob_storage/)).

   </details>

3. **Continuous delivery grows up: each of 10,000 services deploys through canary waves across 30 regions with automated rollback, and a pipeline takes hours.**

   <details><summary>What changes</summary>

   A job holds a runner VM for its whole duration; a deploy that spends hours waiting for metrics
   and approvals would pin idle VMs and hold the environment lock of 6.1 through a runner's
   heartbeats. The decision that flips is the execution model: a deploy pipeline becomes a durable
   workflow in the control plane with timers and waits ([`architecture`](../architecture/) section
   7, and the [`job scheduler`](19-job-scheduler.md) for timers), and only the short steps (push a
   wave, run a smoke test) borrow a runner. Every wave step carries a deployment id that targets
   check, so a retried step is idempotent and a zombie cannot roll a region back to an older
   version. Automated rollback reads SLO burn rates (error rate ÷ allowed error rate) per region
   ([`observability`](../observability/)), and because the control plane now gates every production
   change, its 99.95% target and single-region design from section 7 must be revisited.

   </details>

4. **A large monorepo merges 1,000 pull requests an hour, CI takes 30 minutes, and `main` must never break.**

   <details><summary>What changes</summary>

   Testing each PR serially on top of `main` allows two merges an hour; Little's law says 1,000/hour
   × 0.5 h keeps 500 PRs in flight, so the decision that flips is the unit of CI: a PR is tested on
   top of the *predicted* future `main` that includes the PRs ahead of it (the merge queue of
   section 7). Speculation is expensive: at a 5% PR failure rate, the chance that 20 PRs ahead all
   pass is $0.95^{20} = 0.36$, or 36% (if they fail independently of each other), so deep chains
   mostly waste compute, the dominant cost line of section 11. Partition the queue by the build
   graph, so PRs touching disjoint targets never wait for each other (Uber's SubmitQueue conflict
   analysis), batch the rest and bisect failures in parallel rather than serially, and make
   content-addressed caching and test selection mandatory, because each speculative build repeats
   mostly identical work.

   </details>

---

## 15. Real-world references

- **GitHub Actions documentation**: self-hosted runners communicate over outbound HTTPS long
  polling; jobs receive a scoped `GITHUB_TOKEN`; OIDC for cloud deployments; dependency caching
  with branch scoping and size-based eviction; scheduled workflows can be delayed at the start of
  the hour under high load; matrix strategies capped at 256 jobs per workflow run.
- **GitHub Security Lab**, *Keeping your GitHub Actions and workflows secure* series (2021),
  including *Preventing pwn requests* (`pull_request_target`).
- **Google TAP**: Memon et al., *Taming Google-Scale Continuous Testing*, ICSE-SEIP 2017.
- **Uber SubmitQueue**: Ananthanarayanan et al., *Keeping Master Green at Scale*, EuroSys 2019.
- **Meta predictive test selection**: Machalica et al., *Predictive Test Selection*, ICSE-SEIP 2019.
- **Firecracker**: Agache et al., *Firecracker: Lightweight Virtualization for Serverless
  Applications*, NSDI 2020 (microVMs with fast boot, built for AWS Lambda and Fargate).
- **Build systems**: Mokhov, Mitchell and Peyton Jones, *Build Systems à la Carte*, ICFP 2018;
  Bazel documentation on remote caching and remote execution.
- **Supply-chain incidents**: Codecov Bash Uploader compromise (Codecov security update, April
  2021); CircleCI security incident report (January 2023); tj-actions/changed-files compromise
  (CVE-2025-30066, March 2025); SolarWinds SUNBURST build-system compromise (2020). **SLSA**
  (Supply-chain Levels for Software Artifacts) framework, Google and OpenSSF, 2021.
- **Leases and fencing**: Kleppmann, *How to do distributed locking* (2016), the scenario
  [`consensus`](../consensus/) `lock.hpp` reproduces.

Related designs: [`19-job-scheduler.md`](19-job-scheduler.md) (cron and job dispatch at scale),
[`15-distributed-message-queue.md`](15-distributed-message-queue.md) (the event log),
[`16-metrics-monitoring.md`](16-metrics-monitoring.md) (queue-time SLOs).
