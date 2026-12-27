# Design a cluster scheduler (Borg/Kubernetes-style)

> **Asked at:** Google, Meta, Microsoft (Azure), AWS, Databricks, Uber, Netflix, Stripe and other infrastructure-platform teams, AI labs running GPU fleets, Kubernetes and cloud-platform vendors · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`consensus`](../consensus/), [`reliability`](../reliability/), [`architecture`](../architecture/), [`principal`](../principal/), [`estimation`](../estimation/), [`observability`](../observability/), [`partitioning`](../partitioning/), [`security`](../security/)
> **Prerequisite reading:** [`consensus`](../consensus/) sections 5–9 (Raft and linearizable reads), 12 (etcd) and 13 (leases and fencing tokens) with [`consensus/raft.hpp`](../consensus/raft.hpp) and [`consensus/lock.hpp`](../consensus/lock.hpp); [`reliability`](../reliability/) sections 6, 8 and 14 (admission control, token buckets, cells and static stability); [`architecture`](../architecture/) section 10 with [`architecture/cells.hpp`](../architecture/cells.hpp); [`principal`](../principal/) sections 10–11 with [`principal/capacity.hpp`](../principal/capacity.hpp); [`estimation`](../estimation/) section 7 (why pooling servers wins); [`31-ml-training-platform.md`](31-ml-training-platform.md) for the GPU-only version of this problem.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A cluster scheduler decides **which machine runs which process**, for every team in the company, on
a fleet that costs more than everything else in the infrastructure budget combined. Users declare
what they want ("200 tasks, 2 cores and 8 GiB each, production priority, spread across racks, at
most 5 down at a time"); the scheduler turns that into placements, keeps them alive through
machine failures and kernel upgrades, takes resources away from low-priority work when important
work arrives, and shares the fleet fairly among teams who all believe they deserve more. Google's
Borg, Meta's Twine and Kubernetes are the canonical answers. The interview is not about naming
them: it is about the **objective function** (machines needed for a workload), the **failure
semantics** (what keeps running when the scheduler is down) and the **economics** (each point of
utilization is worth millions per year).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: fleet size, workload mix (services vs batch vs GPU), multi-tenancy, on-prem vs cloud, SLOs | You separate latency-sensitive services from batch and name both |
| 5–12 | Estimates: tasks per cell, placements per second, state size, store writes, failure and drain rates, fleet cost | Numbers that force the design: sampling, a sharded state, budgets on the hot path |
| 12–17 | API (job spec with resources, priority, constraints, gang, disruption budget) and data model (desired vs observed state) | Declarative desired state; what lives in consensus and what does not |
| 17–25 | High-level design: API, state store, scheduler(s), node agents, health, rescheduler, autoscalers; submit and failure flows | Control plane vs data plane; tasks survive a control-plane outage |
| 25–40 | Deep dives: multi-dimensional packing, priorities and preemption, quotas and DRF, scheduler architecture and gangs, state store and node health | Trade-off tables with numbers; Borg/Omega/Mesos lessons, not slogans |
| 40–45 | Utilization economics, observability, evolution to 10x | Cell compaction as the metric; dollars per utilization point; what not to build |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| How many machines, in how many data centers, and how big is one failure domain? | Decides cell size and whether one control plane can hold the state |
| What runs: long-running services, batch, ML training, interactive notebooks? In what mix? | Services hold most resources, batch makes most jobs (Omega: > 80% of jobs are batch, 55–80% of resources go to services); they want different schedulers |
| Shared machines between prod and batch, or separate pools? | Co-location is the biggest utilization lever, and the biggest isolation risk |
| Is capacity fixed (owned data centers) or elastic (cloud, autoscaling)? | Fixed capacity makes preemption and quota central; elastic makes provisioning part of scheduling |
| Do some jobs need all-or-nothing start (MPI, distributed training, Spark executors)? | Gang scheduling changes concurrency control |
| Who are the tenants and how much do they trust each other? | Isolation, admission policies, quota and chargeback |
| What happens to running work if the scheduler is down for an hour? | The answer must be "it keeps running": static stability |

**Functional requirements**

1. Submit, update (rolling), resize and kill **jobs** of N identical **tasks**; each task declares a
   resource vector (CPU, memory, local disk, GPUs, ports), hard and soft constraints, a priority and
   a quota account. Co-scheduled helper processes share a task's envelope (Borg *alloc*, Kubernetes
   *pod*).
2. Place tasks on machines respecting capacity, constraints and failure-domain spreading; start them
   through a node agent; restart or reschedule them on failure.
3. Priorities and preemption; per-team quota per priority band; fair sharing of what is left.
4. Gang (all-or-nothing) placement for jobs that need it, optionally inside one topology domain.
5. Disruption budgets: voluntary disruptions (drains, upgrades, rebalancing, preemption where
   possible) never take more than a job's allowed number of tasks down at once.
6. Node lifecycle: health detection, cordon, drain, repair, return to service.
7. Autoscaling hooks (horizontal, vertical, cluster) and resource reclamation (run batch in the slack
   between what services reserved and what they use).
8. Watch/list APIs for controllers and tooling; an audit trail of every state change.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Placement latency (capacity available) | Prod p99 ≤ 5 s from submit to "running", excluding package/image download; batch p99 ≤ 60 s | Kubernetes' published scalability SLO is p99 ≤ 5 s pod startup excluding image pulls; deploys and autoscaling wait on it |
| Throughput per cell | 400 placements/s sustained; a 20,000-task burst placed within 60 s | Section 2; MapReduce-style jobs arrive as bursts |
| Control-plane availability | 99.99% for the API and scheduler | Borg reports 99.99% for Borgmaster in practice |
| Data-plane availability | Running tasks are unaffected by any control-plane outage | A scheduler outage must not become a fleet outage (section 8) |
| Resource safety | Prod tasks never placed into memory reclaimed from others; at most one live instance of a task index acting on shared state | Overcommit only what you can take back without killing prod; fencing for singletons |
| Disruption | 100% of voluntary disruptions respect budgets; eviction storms are rate-limited | Maintenance is the dominant source of churn (section 2) |
| Efficiency | ≥ 85% of capacity allocated, ≥ 55% average CPU usage in shared cells | The fleet is the budget (section 11) |
| Durability of desired state | RPO 0 for jobs, quota and assignments | Losing the desired state means not knowing what should run |

**Out of scope:** the container runtime and kernel isolation mechanisms (cgroups, namespaces), the
service mesh and load balancing in front of tasks ([`networking`](../networking/)), CI/CD pipelines
([`28-ci-cd-platform.md`](28-ci-cd-platform.md)), cron-style triggering of jobs
([`19-job-scheduler.md`](19-job-scheduler.md)), and the training framework internals of
[`31-ml-training-platform.md`](31-ml-training-platform.md).

---

## 2. Back-of-the-envelope estimates

**Fleet (assumed).** One region, 5 **cells** (a cell is the unit managed by one control plane; Borg's
median cell is about 10k machines). Each cell: 10,000 general machines with 64 vCPU, 256 GiB RAM,
2 TB NVMe, plus 256 GPU nodes with 8 GPUs each (2,048 GPUs).

```math
\text{per cell: } 10{,}000 \times 64 = 640{,}000 \text{ vCPU}, \quad 10{,}000 \times 256 \text{ GiB} = 2.56 \text{M GiB RAM}
```

**Tasks.** Assume 25 tasks per machine on average (Kubernetes is tested up to 110 pods per node; a mix of
large services and small batch tasks lands well below it): 10,256 × 25 ≈ **256,000 running tasks per
cell**, of which ~100,000 belong to ~10,000 long-running service jobs and ~156,000 to ~3,000 batch
jobs of ~50 tasks each.

**Placement rate.** Batch tasks live ~20 min on average, so by Little's law read backwards (starts per
second = tasks running ÷ lifetime) 156,000 ÷ 1,200 s = **130 starts/s**.
Services redeploy about daily: 100,000 ÷ 86,400 ≈ 1.2/s. Rescheduling after failures and drains adds
~0.1/s (below). Total ≈ **131 placements/s ≈ 7,900/min** average; at 3x peak, **~400/s ≈ 24,000/min**.
For scale, the Borg paper reports several cells with arrival rates above 10,000 tasks per minute. A
single 20,000-task batch job submitted at once must place at 20,000 ÷ 60 ≈ **333 tasks/s** by itself to
start within a minute.

**Scheduler CPU.** Checking feasibility and computing a multi-dimensional score for one (task, machine)
pair costs on the order of 1 µs (assumed: a dozen resource and constraint checks plus a few score
terms over cached state).

```math
\text{full scan: } 10{,}256 \text{ machines} \times 1\,\mu\text{s} \approx 10 \text{ ms per task} \Rightarrow \approx 100 \text{ tasks/s per thread}
```

The 400/s peak needs 4 perfectly parallel threads with zero conflicts; the 20,000-task burst takes
200 s single-threaded. Borg's three tricks change the order of magnitude instead: **equivalence
classes** (the 20,000 identical tasks share one feasibility pass), **relaxed randomization** (stop after
"enough" feasible machines: Kubernetes scores 50% of nodes at 100 nodes, 10% at 5,000, never below
5% by default) and **score caching** (rescore a machine only when it changes). Scoring 500 sampled
machines costs 0.5 ms per task → **~2,000 tasks/s per thread**. Borg reports that scheduling a whole
cell's workload from scratch took a few hundred seconds with these techniques and did not finish in
more than 3 days without them. **So what: the throughput problem is algorithmic before it is
architectural.**

**State size.** A job spec (~8 KB) is stored once; a task record (index, machine, state, generation,
timestamps) ~1 KB; a machine record ~4 KB.

```math
256{,}000 \times 1\text{ KB} + 13{,}000 \text{ jobs} \times 8\text{ KB} + 10{,}256 \times 4\text{ KB} \approx 256 + 104 + 41 \approx 400 \text{ MB}
```

That fits in RAM on every control-plane replica (a busy Borgmaster uses 10–14 cores and up to
50 GiB of RAM). In Kubernetes every pod object repeats its full spec (a few KB, more with managed
fields): 256,000 × 5 KB ≈ 1.3 GB, under etcd's 8 GiB suggested maximum but **above the 150,000-pod and
5,000-node envelope Kubernetes is tested for**. One cell here is two to three Kubernetes clusters, or
a Borg-style store that does not repeat specs per task.

**Writes to the consensus store.** A task lifecycle costs ~5 writes (create, assign, running,
terminated, delete): 131 × 5 ≈ **655 writes/s** average, ~2,000/s peak. Now the trap: if each node
renews a liveness lease *through the store* every 10 s (Kubernetes' default), that is 10,256 ÷ 10 ≈
**1,026 writes/s**, constant, more than all scheduling at average load. Resource usage (one sample
per task per 10 s) is 256,000 ÷ 10 = **25,600 samples/s**. etcd's own benchmark reaches ~44,000
writes/s of 256-byte values with 1,000 concurrent clients on a 3-member cluster, and ~580/s for one
sequential client: KB-sized objects, fsync per commit and watch fan-out shrink that. **So what:**
desired state and assignments go through consensus; liveness goes through the agents' connection
to soft-state link shards (Borg polls each Borglet every few seconds and forwards only diffs); usage
goes to a metrics pipeline. Never the other way round.

**Failures and drains.** Assume ~2 unplanned machine outages per machine-year and a monthly
kernel/firmware rollout that drains every machine once:

```math
\text{unplanned: } \frac{10{,}256 \times 2}{365} \approx 56/\text{day} \qquad \text{drains: } \frac{10{,}256 \times 12}{365} \approx 337/\text{day} \approx 14/\text{hour}
```

At 25 tasks per machine that is ~1,400 task restarts per day from failures and **~8,400 from planned
maintenance**. **So what:** voluntary disruption is 6x the involuntary kind; disruption budgets and
drain orchestration sit on the daily hot path, not in an appendix.

**Money.** Canonical prices ([`README.md`](README.md) section 5): a 4 vCPU / 16 GiB VM is ~\$140/month
on demand; a 64 vCPU / 256 GiB machine is 16 of those, \$2,240/month, ~\$896/month at the 3-year
commitment factor of 0.40. GPUs at the \$2.50/GPU-hour assumption of
[`24-llm-serving-platform.md`](24-llm-serving-platform.md):

```math
10{,}000 \times \$896 \approx \$9.0\text{M} \qquad 2{,}048 \times \$2.50 \times 730 \approx \$3.7\text{M} \qquad \text{cell} \approx \$12.7\text{M/month}
```

One percentage point of CPU-fleet efficiency is **~\$90k/month per cell**, ~\$5.4M/year for the
region. The control plane (section 11) costs ~0.25% of the cell. **So what: spend engineering on
placement quality, reclamation and right-sizing, never on shaving control-plane machines.**

---

## 3. API design

The API is **declarative**: clients write desired state, controllers converge the world to it.
Every object carries a `generation` (bumped on spec change) and a store `revision` used for
optimistic concurrency and watches.

**Submit a job** (`POST /v1/cells/{cell}/jobs`, idempotent on `job_name` + `request_id`):

```json
{
  "request_id": "7f3c1e2a-5b9d-4c11-9e0f-2d6a8b4c0e91",
  "job_name": "ads-ranker-canary",
  "owner": "team-ads",
  "quota_account": "ads-prod",
  "priority": { "band": "production", "value": 200 },
  "task_count": 200,
  "task": {
    "package": "registry/ads-ranker@sha256:4be1...",
    "resources": { "cpu_millis": 2000, "memory_mib": 8192, "local_disk_gib": 20, "ports": 2 },
    "limits":    { "cpu_millis": 4000, "memory_mib": 8192 },
    "appclass": "latency_sensitive"
  },
  "constraints": {
    "hard": [ { "attr": "arch", "op": "eq", "value": "x86_64" } ],
    "soft": [ { "attr": "kernel", "op": "ge", "value": "6.6" } ],
    "spread": { "domain": "rack", "max_skew": 1 }
  },
  "gang": null,
  "disruption_budget": { "max_unavailable": 5 },
  "preemption_notice_s": 30
}
```

**Response** (`202 Accepted` after the job is durable, before placement):

```json
{ "job_id": "c3/ads-ranker-canary", "generation": 1, "revision": 918273645,
  "admission": "ADMITTED", "pending_tasks": 200 }
```

Errors: `QUOTA_EXCEEDED` (admission: the account lacks quota at that band; Borg rejects these
immediately at submission, it does not queue them), `INFEASIBLE` (no machine in the cell can ever
satisfy the hard constraints: tell the user now rather than leave the job pending forever),
`CONFLICT` (stale `generation` on update), `RATE_LIMITED` (per-client token bucket on the API, see
[`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp) `TokenBucket`).

**Gang jobs** add `"gang": { "min_member": 512, "topology": { "domain": "pod", "count": 1 },
"timeout_s": 600 }`: place at least 512 tasks inside one topology domain or none at all.

**Other calls**

| Call | Semantics |
|---|---|
| `PATCH /jobs/{id}` with `generation` | Rolling update; the controller replaces tasks within `max_unavailable` and skips changes that would exceed it |
| `GET /jobs/{id}/tasks?continue=…` | Paginated list at a fixed `revision`, so pages are a consistent snapshot |
| `WATCH /tasks?selector=…&from_revision=r` | Stream of changes after revision r; `410 GONE` if r was compacted, then re-list |
| `POST /tasks/{id}/eviction` | Voluntary eviction; returns `429` if it would violate the budget, so drains wait instead of breaking services |
| `POST /machines/{id}:drain` | Cordon, then evict through the eviction API in budget-respecting order |
| `GET /quota/{account}` | Granted, used and borrowed resources per band and cell |

**Node agent protocol.** The control plane polls each agent (Borg style) or each agent holds a watch
on its own assignments (Kubernetes style). Polling lets the control plane own the communication rate
and avoids reconnect storms after an outage; watches give lower latency. Either way, an agent reports
its **full** state each time and the link layer forwards only differences to the master. Every
assignment carries an `assignment_epoch` the agent echoes back, so a stale instruction from a
deposed master is rejected ([`consensus/lock.hpp`](../consensus/lock.hpp), fencing tokens).

**Auth.** mTLS for agents and controllers; per-account RBAC on jobs; admission policies that reject
privileged specs (host networking, host paths) outside allow-listed accounts (section 9).

---

## 4. Data model and storage choice

**Desired state and assignments** live in a replicated, linearizable store per cell (Raft or Paxos,
5 replicas, the [`consensus`](../consensus/) module). **Observed state** (liveness, usage) lives in
memory in the control plane and in a time-series store. **History** goes to an append-only event log
archived to object storage for offline analysis and replay.

| Entity | Key | Main fields | Store |
|---|---|---|---|
| Job | `/c/{cell}/jobs/{job_id}` | owner, quota_account, priority, task_count, spec (once), constraints, gang, budget, generation | Consensus |
| Task | `/c/{cell}/tasks/{job_id}/{index}` | state (pending, assigned, running, dead), machine_id, assignment_epoch, generation, resources, last_checkpoint_at | Consensus |
| Machine | `/c/{cell}/machines/{machine_id}` | capacity vector, attributes (rack, power domain, arch), state (up, cordoned, draining, down), agent_epoch | Consensus (spec), memory (liveness) |
| Quota | `/quota/{account}/{cell}/{band}` | resource vector, validity period | Consensus (global quota service) |
| Reservation | `/c/{cell}/reservations/{id}` | machines or topology block, holder, expires_at | Consensus |
| Usage sample | `(task_id, ts)` | CPU, memory, I/O | Time-series DB |
| Event | `(cell, revision)` | every state transition | Log, then object storage |

| Access pattern | Rate | Served by |
|---|---|---|
| Scheduler reads all pending tasks and all machines | continuous | In-memory cache fed by a watch, never a range scan per decision |
| Commit an assignment if the machine has not changed | ~400/s peak | Compare-and-swap on the machine's version or resource ledger |
| Agent fetches its assignments | every few seconds per machine | Link shards (stateless, partitioned by machine) |
| "Is machine M alive?" | 10,256 per poll period | Memory in link shards; only transitions are written |
| Quota check at submit | ~3 jobs/s | Quota table, cached with revision check |
| "Why is my job pending?" | human | Scheduler's last decision record per equivalence class |
| Capacity planning, policy simulation | offline | Store checkpoints + event archive replayed in a simulator |

**Why not a relational database?** It would work for 655 writes/s, but the scheduler needs
watches (change streams from a revision), compare-and-swap on many keys, and a leader lease; a
small consensus store provides all three with less machinery. Mesos took the opposite extreme:
the master is **soft state**, rebuilt from agents and framework schedulers after failover, with
ZooKeeper only for leader election. That makes failover simple but loses durable desired state,
which is why Borg and Kubernetes persist it.

---

## 5. High-level design

```mermaid
flowchart LR
    U["Users, CI, workflow systems"] --> CR["Cell router<br/>job to cell"]
    CR --> API["API servers<br/>authn, validation, admission"]
    API --> Q["Quota service<br/>per account and band"]
    API --> ST["Cell state store<br/>Raft, 5 replicas"]
    ST -.->|watch| SCH["Main scheduler<br/>cached cell state"]
    ST -.->|watch| GS["Gang and batch scheduler<br/>owns reserved blocks"]
    SCH -->|"commit: CAS on machine version"| API
    GS -->|"commit: all-or-nothing"| API
    ST -.->|watch| LS["Link shards<br/>poll agents, send diffs"]
    LS --> AG["Node agents<br/>one per machine"]
    AG --> T["Tasks in containers"]
    LS -->|"liveness transitions"| HC["Health controller<br/>rate-limited eviction"]
    HC --> API
    RS["Rescheduler<br/>drains, defrag, budgets"] --> API
    AG -->|usage| TS["Usage metrics<br/>time-series DB"]
    TS --> REC["Reclamation and<br/>vertical autoscaler"]
    REC --> API
    ST -.->|"events, checkpoints"| ARC["Event archive<br/>object storage"]
    ARC --> SIM["Simulator<br/>replays real cells"]
```

**Walkthrough.**

- **Cell router.** Picks a cell for a new job (quota, capacity, data locality, user preference) and
  never splits a job across cells, which is Borg's rule too: cells are independent so that operator
  errors and failures do not propagate. [`architecture/cells.hpp`](../architecture/cells.hpp)
  (`CellRouter`) is the same idea for tenants.
- **API servers.** Stateless; authenticate, validate, apply admission (quota at the requested band,
  policy), write to the store, and serve watches. They are the only writers to the store.
- **State store.** One Raft group per cell. Holds jobs, tasks, machines, reservations. Every
  assignment is a conditional write, so a scheduler working from a stale cache cannot double-book a
  machine.
- **Schedulers.** A main scheduler for services and ordinary batch, operating on a cached copy of
  cell state, plus specialized schedulers (gang/batch, GPU) that commit through the same
  conditional-write path. This is how Borg evolved: the scheduler was split into a separate process
  working on a cached copy, and the master accepts its assignments unless they are based on stale
  state, "similar in spirit" to Omega's optimistic concurrency.
- **Link shards and agents.** Each control-plane replica runs stateless link shards that talk to a
  slice of the agents; the agent reports full state, the shard forwards diffs. Agents start and kill
  tasks, enforce cgroup limits, and **keep running their tasks when the control plane is
  unreachable**.
- **Health controller and rescheduler.** Turn liveness transitions into rate-limited evictions;
  orchestrate drains and defragmentation through the budget-aware eviction API.
- **Reclamation and autoscalers.** Estimate each task's real need from usage; lower reservations so
  batch can use the slack; resize jobs.
- **Archive and simulator.** The single most valuable tool for policy work: replay a real cell's
  checkpoint against a new policy and count machines (Borg's Fauxmaster).

**Critical path 1: submit, place, preempt, start.**

```mermaid
sequenceDiagram
    participant C as Client
    participant A as API server
    participant Q as Quota
    participant S as State store
    participant SC as Scheduler
    participant L as Link shard
    participant N as Node agent
    C->>A: SubmitJob 200 tasks, prod band
    A->>Q: enough quota at prod band?
    Q-->>A: yes
    A->>S: write job and 200 pending tasks
    S-->>A: committed at revision r
    A-->>C: 202 ADMITTED
    S-->>SC: watch event: pending tasks
    SC->>SC: feasibility and scoring once per equivalence class
    SC->>A: evict 2 batch tasks on machine m17, notice 30 s
    A->>S: mark victims terminating
    SC->>A: assign task 0 to m17 if m17 version is v41
    A->>S: CAS on m17 version v41
    S-->>A: ok, now v42
    S-->>L: watch event: assignment for m17
    L->>N: next poll: start task 0, epoch 7
    N-->>L: running
    L->>A: diff: task 0 running
    A->>S: write state running
```

**Critical path 2: a machine stops answering.**

```mermaid
sequenceDiagram
    participant N as Node agent m17
    participant L as Link shard
    participant H as Health controller
    participant A as API server
    participant SC as Scheduler
    N--xL: polls time out
    L->>H: m17 missed 3 polls
    H->>H: grace period, then how many in this zone are down?
    H->>A: mark m17 down, evict its tasks, rate limited
    A-->>SC: tasks of m17 pending again
    SC->>A: assign replacements, new assignment epoch
    Note over N: if m17 was only partitioned, its tasks keep running<br/>singletons must lose their lease before replacements act
```

---

## 6. Deep dives

### 6.1 Multi-dimensional bin packing and scoring

Each machine is a vector (CPU, memory, disk, GPUs, ports) and so is each task. Placement has two
phases: **feasibility** (constraints and enough *available* resources, counting resources held by
lower-priority tasks that could be preempted) and **scoring** (pick the best feasible machine).
Scoring is where the money is, because the failure mode is **stranding**: resources that cannot be
used because another dimension on the same machine is full.

**A stranding example** (capacity 64 vCPU / 256 GiB). Machine A has (40 vCPU, 40 GiB) free, machine
B (10 vCPU, 160 GiB). A CPU-heavy task asks for (8 vCPU, 8 GiB). Normalize free resources by capacity, as
(CPU share, memory share): A = (40/64, 40/256) = (0.625, 0.156), B = (0.156, 0.625). "Best fit on CPU"
picks B, leaving (2 vCPU, 152 GiB): 152 GiB
that almost no task can use with 2 cores. A score that minimizes the gap between normalized free
dimensions picks A: A goes from gap 0.469 to (0.500, 0.125), gap 0.375; B would go to (0.031, 0.594),
gap 0.563. Same task, same total utilization, very different future.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Worst fit / spread (E-PVM; Kubernetes `LeastAllocated`, the default) | Prefer the least-loaded machine | Headroom for load spikes; fewer noisy neighbours | Fragments the cell; large tasks cannot find a machine | Latency-sensitive services, small clusters |
| Best fit / pack (`MostAllocated`) | Prefer the fullest machine that fits | Leaves empty machines for large tasks; enables scale-down | Punishes mis-estimated requests; bursty tasks collide | Batch, autoscaled cloud clusters |
| Alignment (Tetris, SIGCOMM 2014) | Score = dot product of task demand and machine free vector (CPU × CPU + memory × memory). The task above is (0.125, 0.031): A scores 0.083, B 0.039 | Matches shapes, reduces stranding | Needs normalization and weights per dimension | Mixed CPU-heavy and memory-heavy workloads |
| Hybrid stranding-aware (Borg) | Minimize stranded resources plus preemption cost, package locality, failure-domain spread, priority mix | Borg reports ~3–5% better packing efficiency than best fit | Many weights to tune; needs a simulator | **Default for shared cells** |
| Global optimization (Quincy, Firmament: min-cost flow) | Solve placement for many tasks at once | Near-optimal; handles locality and fairness in one model | Solver latency and complexity; Firmament showed it can be sub-second at scale | Batch-heavy clusters where data locality dominates |

**Choice:** a hybrid score as a weighted sum: stranding after placement (normalized gap),
preemption cost (number and priority of victims), package/image already on the machine (Borg's median
task startup was ~25 s, ~80% of it package installation), failure-domain spread for the job, and a
mix of high- and low-priority tasks on each machine so prod can grow into batch's space in a spike.
At 3–5% better packing than best fit, the score is worth \$270k–450k/month per cell (section 2).
Tune weights only in the simulator against **cell compaction** (section 12).

**Fine-grained requests, not buckets.** Borg found that rounding CPU and memory requests up to the
next power of two would need 30–50% more resources in the median cell; no small set of shapes fits
real tasks. Offer arbitrary vectors; the scheduler, not the user, absorbs the shape diversity.

**Scaling the search.** Equivalence classes (score once for identical tasks), score caching
(invalidate on machine or task change) and sampling until enough feasible machines are found
(section 2). Sampling costs placement quality: the best machine may never be scored. Keep a floor
(Kubernetes: never below 5% of nodes by default) and check quality in the simulator, not in prod.

### 6.2 Priorities, preemption and disruption budgets

When more work arrives than fits, something waits or something dies. Borg defines non-overlapping
**priority bands**, from highest: monitoring, production, batch, best effort. A higher-priority task
may preempt a lower one. Two rules make that safe:

1. **No preemption inside the production band.** Otherwise a prod task bumps a slightly lower prod
   task, which bumps another: a preemption cascade. Borg disallows prod-on-prod preemption for this
   reason; fine-grained priorities still order work *within* batch (a MapReduce master above its
   workers).
2. **Notice before kill.** The victim gets `SIGTERM`, finishes in-flight requests and saves state,
   then `SIGKILL`. Borg reports the notice is delivered about 80% of the time (the preemptor may set a
   delay bound). Kubernetes gives victims their graceful termination period and records the pending
   pod's `nominatedNodeName` so the freed space is not stolen.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| No preemption | High-priority work waits in the queue | Simple; nothing is killed | Prod waits behind long batch; needs permanent headroom | Small or dedicated clusters |
| Strict priority preemption | Any higher priority evicts any lower | Prod always starts fast | Cascades; starvation; priority inflation by users | Never alone |
| Bands + no intra-prod preemption + cost-aware victims | Pick the minimal victim set on the best machine: lowest priorities, fewest tasks, least work since last checkpoint, no budget violations | Fast prod placement, bounded waste | Victim search adds latency; needs checkpoint metadata | **Default** |
| Preempt to reserve | Free space, nominate it, let it drain before binding | No double-booking during grace periods | Capacity idle during grace | Long grace periods, GPUs |
| Migrate instead of kill | Checkpoint and restart elsewhere, or live-migrate VMs | No lost work | Expensive; needs application support | VMs (Borg migrates VM tasks), checkpointable batch |

**Victim cost.** Preempting a 4-vCPU batch task 25 minutes after its last checkpoint wastes
4 × 25 = 100 vCPU-minutes plus its restart time. Score candidate victim sets by resources × time since
checkpoint and prefer sets that free the *right shape*: evicting three 1-GiB tasks does not help a
task that needs 16 GiB. Rate-limit preemptions per cell with a token bucket
([`reliability`](../reliability/) section 8): a burst of 1,000 preemptions also means 1,000
checkpoint uploads and re-placements at once.

**Disruption budgets** bound *voluntary* disruption: drains, upgrades, rebalancing and (best effort)
preemption. Kubernetes' PodDisruptionBudget (`minAvailable` or `maxUnavailable`) is enforced by the
eviction API; the scheduler respects it during preemption only on a best-effort basis. Borg likewise
limits the rate of task disruptions and the number of a job's tasks that can be down at once, and
skips rolling-update steps that would exceed it. *Involuntary* disruptions (machine death) are not
budgeted, which is why spreading across machines, racks and power domains is part of scoring.

**Drain math.** 14 drains/hour, ~25 tasks each. A 200-task service with `max_unavailable: 5`
spread one task per machine is touched by about 14 × 200 ÷ 10,256 ≈ 0.27 drains/hour (each drain hits one of
10,256 machines, and 200 of them run a task of ours): never close to
its budget. A 3-replica quorum service with `max_unavailable: 1` serializes the drains of its three
machines and wants its **leader last** (Twine's TaskControl API exists for exactly this: an application
can ask Twine to restart ZooKeeper followers first and the leader last). **Budget deadlock:** a budget
of zero blocks every drain forever, including security patches. Policy: a zero budget is rejected at
admission for jobs with more than one task; a drain blocked for more than N hours pages the owner,
then escalates to a forced eviction for critical patches.

### 6.3 Quotas and fairness: admission, then DRF

Two different questions, often confused: **quota** decides *whether a job may be admitted* at a
priority (a capacity-planning contract); **fair share** decides *whose pending work goes next* when
admitted work exceeds free capacity.

**Quota (Borg's model).** Quota is a resource vector at a priority, for a period of time (e.g. "20 TiB
of RAM at prod priority in cell xx until the end of July"). Quota checking is part of **admission
control**, not scheduling: jobs without quota are rejected at submission. Production-priority quota is
limited to the cell's real capacity, so admitted prod work always fits; lower-priority quota can be
oversold, and every user has unlimited quota at priority zero (which is often hard to use because the
cell is oversubscribed). Higher-priority quota costs more. This ties the scheduler to capacity planning:
quota sold is the forecast that [`principal/capacity.hpp`](../principal/capacity.hpp) (`plan`,
`procurement`) turns into machines.

**Fair share with several resources.** With one resource, max-min fairness is obvious. With CPU and
memory, users have different bottlenecks. **Dominant Resource Fairness** (Ghodsi et al., NSDI 2011)
equalizes each user's **dominant share**: the largest fraction of any one resource they hold.

The paper's example: 9 CPUs and 18 GB; user A's tasks need ⟨1 CPU, 4 GB⟩ (each task is 1/9 of CPU,
2/9 of memory: memory-dominant); user B's need ⟨3 CPU, 1 GB⟩ (1/3 of CPU, 1/18 of memory:
CPU-dominant). With $x$ tasks of A and $y$ tasks of B, DRF makes both numbers as large as the two capacities
allow while the dominant shares stay equal:

```math
\max (x, y) \;\text{ s.t. }\; x + 3y \le 9,\;\; 4x + y \le 18,\;\; \tfrac{2x}{9} = \tfrac{y}{3}
```

Equal shares mean $y = 2x/3$. CPU then allows $x + 2x \le 9$, memory up to $x = 3.9$, so CPU runs out first at
$x = 3$, $y = 2$: A gets ⟨3 CPU, 12 GB⟩, B gets ⟨6 CPU, 2 GB⟩, both with dominant share
2/3. Online, DRF is **progressive filling**: launch the next task of the user with the lowest
dominant share that still fits.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Static partitions per team | Team A owns machines 1–2,000 | Isolation; easy to explain | Idle partitions while others queue; Borg estimates segregating prod and non-prod alone needs 20–30% more machines | Contractual isolation, regulated tenants |
| FIFO | First come, first placed | Simple | One big job starves everyone | Single tenant |
| Slots / single-resource max-min | Fair on one dimension (CPU or slots) | Simple, well understood | Ignores memory; CPU-light memory hogs get a free ride | Homogeneous tasks |
| Asset fairness | Equalize the sum of shares across resources | Intuitive | The DRF paper proves it violates sharing incentive and bottleneck fairness | Avoid |
| CEEI (market) | Equal budgets, market-clearing prices | Economists' favourite | Not strategy-proof, violates population monotonicity (DRF paper) | Avoid for online scheduling |
| **Quota at admission + weighted DRF among accounts** | Quota bounds admission per band; DRF (weights = quota) orders pending work; idle quota is lent as preemptible capacity | Sharing incentive, strategy-proof, envy-free, Pareto efficient (DRF's four properties) | DRF is not resource-monotonic: adding capacity can lower someone's share; needs preemption to reclaim lent capacity | **Default** |

In plain words: nobody is worse off than with a fixed 1/n slice of the cluster (sharing incentive), lying
about your needs does not pay (strategy-proof), nobody would swap shares with somebody else (envy-free), and
nobody can get more unless somebody gets less (Pareto efficient).

Strategy-proofness matters more than it looks: the DRF authors report anecdotal evidence from cloud
operators that users try to game allocations, and a policy where inflating your request gets you more
guarantees that everyone inflates. In practice you nest it: hierarchical accounts (org → team →
project), DRF at each level, and **borrowing**: unused guaranteed capacity is lent to other accounts at
a preemptible band and reclaimed with notice when the owner needs it.

### 6.4 Scheduler architecture, throughput and gang scheduling

The Omega paper (EuroSys 2013) is the map of the option space: monolithic, statically partitioned,
two-level (Mesos), and shared-state.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Monolithic, single path | One scheduler, one queue, one algorithm | Global view; simple correctness | Head-of-line blocking: a slow decision for a big service job stalls fast batch decisions; every new policy goes into one codebase | Up to a few thousand machines (Kubernetes' default scheduler) |
| Monolithic, multi-path | One scheduler, different code paths per job type | Fast path for simple jobs | Still one serialization point | Borg before Omega's ideas |
| Two-level (Mesos) | A central allocator offers resources (DRF or priority) to framework schedulers, which accept or reject | Frameworks evolve independently; data locality via delay scheduling (1–5 s waits gave nearly optimal locality) | **Pessimistic**: a framework sees only what it was offered; no preemption or global view; gang needs **hoarding**, which wastes resources and can deadlock | Many independent frameworks with short tasks |
| Shared state, optimistic (Omega) | Each scheduler has a full copy of cell state, decides in parallel, commits a transaction; conflicts are detected and retried | Parallel schedulers with full visibility; no head-of-line blocking; per-workload policies | Wasted work on conflicts; cluster-wide policies (fairness) need agreement between schedulers | **Large shared cells with heterogeneous workloads** |
| Fully distributed (Sparrow, SOSP 2013) | Many schedulers probe a few random machines (batch sampling) and use late binding | Millisecond decisions at very high task rates | Weak global policies; poor for big, constrained, long-running tasks | Sub-second tasks, analytics queries |

**Why a single queue breaks.** Omega's simulations modelled decision time as
$t_{\text{decision}} = t_{\text{job}} + t_{\text{task}} \times \text{tasks}$, using $t_{\text{job}} = 0.1$ s and
$t_{\text{task}} = 5$ ms based on Google's production scheduler. A 1,000-task service job then takes
0.1 + 1,000 × 0.005 = **5.1 s**. If such jobs arrive at 0.2/s, the scheduler is busy 0.2 × 5.1 = 102% of
the time: the queue grows without bound and every 10-task batch job (0.15 s of work) waits behind it.
The scheduler's **busyness** (arrival rate × decision time) is the number to watch, exactly like
utilization in an M/M/1 queue ([`estimation`](../estimation/) section 6): the average time in the system
grows as 1/(1 − busyness), so at 90% it is already 10 decision times.

**The cost of optimism.** With per-machine version numbers, a placement conflicts if another
scheduler committed to the same machine during your decision window. With $r$ = 400 placements/s by
others, a decision window $t$ = 1 s and $N$ = 10,256 machines, each of the $rt$ = 400 other placements hits
your machine with chance $1/N$. At least one does with chance $1 - (1 - 1/N)^{rt}$, which for small values is
about $rt/N$:

```math
P(\text{conflict per task}) \approx \frac{r\,t}{N} = \frac{400 \times 1}{10{,}256} \approx 3.9\%
```

Retrying 3.9% of individual tasks is cheap. Omega distinguishes **incremental transactions** (accept
all non-conflicting placements, retry the rest: the default) from **all-or-nothing** transactions
(needed for gangs). For an all-or-nothing gang of 1,000 tasks on distinct machines:

```math
P(\text{gang commits}) \approx (1 - 0.039)^{1000} \approx e^{-0.039 \times 1000} = e^{-39} \approx 0
```

(For small $p$, $(1 - p)^n \approx e^{-pn}$: 0.9¹⁰ = 0.35 and $e^{-1}$ = 0.37.)

Even with **fine-grained conflict detection** (conflict only if the machine no longer *fits*, say
30% of the time it was touched): $(1 - 0.012)^{1000} \approx e^{-12}$, still essentially never. Omega
observed that coarse-grained detection raises conflict rates 2–3x and recommends all-or-nothing only at
job granularity. **Gangs need a different mechanism than optimism.**

**Gang scheduling.** A distributed training job, an MPI program or a Spark job with a fixed executor
count is useless until all of its members exist. Placing members one by one causes the classic
deadlock: two 1,024-GPU jobs each get half of 2,048 free GPUs and both wait forever.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Per-task placement | Ignore gang semantics | Simple | Deadlock and idle partial gangs | Never for gangs |
| Hoarding (Mesos-style) | Accept resources incrementally until the gang is complete | Works without scheduler support | Holds idle resources; can deadlock | Legacy frameworks |
| Optimistic all-or-nothing transaction | Commit every member at once | Correct | Starves under concurrency (math above) | Small gangs, quiet cells |
| **Quota-level admission + block reservation** | Admit the whole gang against quota first (Kueue-style), then lease a topology block (a rack, pod or GPU island) to the gang scheduler, place all members inside it, commit, release the lease | No conflicts inside the block; no partial gangs; topology-aware | Blocks may wait for running work to end; needs backfill | **Default for gangs** |

**Choice:** the main scheduler places ordinary tasks with incremental optimistic commits; gang jobs
are admitted whole against quota, then the gang scheduler takes a **lease on a block** (a
reservation object with an expiry, from the consensus store: [`consensus`](../consensus/) section
13) so no other scheduler writes there; when the block is short, it stops admitting new long tasks
into it and backfills only work that will finish before the reservation starts (Slurm-style backfill,
deep-dived for GPUs in [`31-ml-training-platform.md`](31-ml-training-platform.md) section 6.1). A
reservation that has not filled within `timeout_s` is released, so gangs cannot hoard. On Kubernetes
this is Kueue or Volcano, or the coscheduling plugin; recent releases add a feature-gated PodGroup API
with an all-or-nothing `minCount` and topology-aware placement in kube-scheduler itself.

### 6.5 Control-plane state, node health and failure semantics

**What goes into consensus.** Only what must survive a control-plane failure and must have one
agreed order: jobs, task assignments with their epochs, machine specs and states, quota,
reservations. Everything else is either soft state (liveness, rebuilt from agents in seconds) or
telemetry (usage, best effort). This is the [`consensus`](../consensus/) section 12 rule for
etcd-like stores: small values, low write rates, "it is not a database".

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Generic KV with watch (etcd, Kubernetes) | Every object is a key; controllers watch prefixes | Uniform API; ecosystem of controllers | 1.5 MiB request cap, 2 GiB default quota (8 GiB suggested max); every write is an fsync and a Raft round; objects repeat specs | Up to ~5,000 nodes / 150,000 pods per cluster |
| In-memory state machine + Paxos log + checkpoints (Borgmaster) | Each of 5 replicas holds the cell in RAM; the log and periodic checkpoints are persisted | Fast; compact (specs once per job); checkpoints feed the simulator | Custom software; single elected master per cell | 10k-machine cells |
| Soft-state master (Mesos) | Master rebuilds state from agents and frameworks after failover; ZooKeeper elects the leader | Trivial failover; little to persist | Desired state lives in frameworks; no global durable view | Two-level designs |
| Sharded control plane (Twine) | One logical control plane per region, schedulers sharded by entitlement (quota), shards movable | Scales past one consensus group; jobs move between clusters | Cross-shard operations; more moving parts | ~1M machines per region |

**Choice:** one Borgmaster-style replicated state machine per cell (5 replicas: survives two
failures, see the quorum math in [`consensus`](../consensus/) section 4), with link shards on each
replica for agent communication. If you build on Kubernetes, the same principle: keep `Event` objects
in a separate etcd (the Kubernetes large-cluster guide suggests it), and keep etcd's WAL fsync p99
under ~10 ms, because **etcd disk latency is API latency**.

**Node health.** Two numbers set the trade: detection time versus false positives.

- Kubernetes defaults: each kubelet renews a `Lease` every 10 s; after `node-monitor-grace-period`
  (50 s) the node is `Unknown`; pods are evicted 5 minutes later; evictions are rate-limited to 0.1
  nodes/s (one node per 10 s). If at least 55% of a zone's nodes are unhealthy, the rate drops to
  0.01 nodes/s (or stops in small clusters), and if *every* zone is unhealthy, nothing is evicted: the
  controller assumes the problem is its own connectivity.
- Borg: the master polls each Borglet every few seconds; after several missed polls the machine is
  marked down and its tasks are rescheduled, but **finding new places for tasks from unreachable
  machines is rate-limited**, because the master cannot distinguish a large-scale failure from a
  network partition.

The rate limit is the important part. A rack switch failure (40 machines) at 0.1 nodes/s starts 40
machines' worth of evictions over 400 s: fine. A partition that hides 3,000 machines in a zone of
~3,400 (88%, above the 55% threshold) would, at the reduced 0.01/s, take 3,000 ÷ 0.01 = 300,000 s ≈ 83 hours: effectively a stop, which
is the intent. Rescheduling 75,000 tasks onto the remaining zones would overload them, and the
"dead" tasks are probably still serving. This is the metastable-failure lesson of
[`reliability`](../reliability/) section 7 applied to a control plane.

**Partitioned, not dead.** Tasks on a partitioned machine keep running. For replicated stateless
services, two copies for a while are harmless. For **singletons** (a shard primary, a cron leader),
the replacement must not act until the old instance's lease has expired, and resources must reject
the old instance's writes by **fencing token** (`assignment_epoch`), exactly the scenario
[`consensus/lock.hpp`](../consensus/lock.hpp) reproduces with a GC pause.

**Static stability.** Borg's key design feature: already-running tasks keep running when the
Borgmaster or a task's Borglet goes down. The control plane is needed to *change* the world, never to
*keep* it. Two public outages show the cost of forgetting this: Google's June 2019 network incident
(maintenance automation descheduled network control-plane jobs in several locations at once;
[`../case_studies/postmortems.md`](../case_studies/postmortems.md#9-google-cloud-automation-descheduled-the-network-control-plane-2019-06-02))
and OpenAI's December 2024 outage (a new telemetry service made thousands of nodes issue expensive
Kubernetes API calls, the API servers in most large clusters fell over, and DNS-based service
discovery, which depended on the control plane, took the data plane down with it).

---

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 1x (10k machines, 256k tasks per cell) | Scheduler CPU on bursts; Kubernetes' tested envelope | Equivalence classes, sampling, score caching; Borg-style store or 2–3 Kubernetes clusters per cell |
| 10x tasks per cell (short batch, ~1,300 placements/s) | One scheduler thread per decision path; store writes ~6,500/s | Parallel schedulers with incremental optimistic commits; batch placement in bulk transactions; move task-completion churn to a batch-specific fast path (Sparrow-style sampling for sub-minute tasks) |
| 10x machines per region (100k–500k) | One consensus group per region; human operations per cell | More cells, not bigger ones; or a sharded regional control plane (Twine shards schedulers by entitlement and moves jobs across clusters) |
| 100x (millions of machines, many regions) | Global quota consistency; capacity planning by hand | Global quota service with per-cell leases of quota; automated cell turn-up; capacity forecasting from quota sales ([`principal/capacity.hpp`](../principal/capacity.hpp) `fit_growth`, `procurement`) |

**How big should a cell be?** Bigger pools pack better: the Borg paper shows that splitting cells into
smaller ones needs more machines, the same reason M/M/c beats c separate M/M/1 queues
([`estimation`](../estimation/) section 7). Smaller cells limit the blast radius of a bad control-plane
push or a store corruption ([`architecture/cells.hpp`](../architecture/cells.hpp) `expected_blast`). Pick
the largest size that (a) one consensus group and one scheduler can hold with 3x headroom (section 2),
(b) maps to a physical failure domain (one building or cluster), and (c) you are willing to lose for an
hour. That is why ~10k machines keeps reappearing.

**Multi-region.** Jobs run in one cell; services get multi-region availability by running a job per
region behind global load balancing, not by stretching a cell's consensus group across regions (every
assignment would pay a WAN round trip: [`consensus`](../consensus/) section 10). Quota is global
(sold per cell and region); the cell router places batch jobs where quota and data are.

**Autoscaling: three loops that must not fight.**

1. **Vertical** (right-size requests from observed usage). Google's Autopilot (EuroSys 2020) cut the
   average relative slack of jobs from 46% (manual limits) to 23% and reduced the number of jobs
   severely impacted by OOMs by a factor of 10.
2. **Horizontal** (task count from load). Needs a cool-down longer than task startup (~25 s median in
   Borg, often minutes with image pulls) or it oscillates.
3. **Cluster** (machines from pending work, cloud only). The Kubernetes Cluster Autoscaler scans
   every 10 s, adds nodes when pods are unschedulable, and removes a node when its requests stay below
   50% of allocatable for 10 minutes and its pods fit elsewhere.

The interaction to call out: a vertical scaler that shrinks requests makes the cluster scaler remove
nodes, which leaves no headroom for the horizontal scaler's next spike. Order them: vertical changes
are rate-limited and applied at task restart; cluster scale-down respects disruption budgets and a
minimum headroom; scale-up of capacity is driven by pending work *plus* forecast, not by pending work
alone. On owned hardware there is no loop 3: capacity is a quarterly procurement decision, which is
why reclamation and overcommit matter more there.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Elected master crashes | Lease expiry in the replica group (~seconds) | New master from the 5 replicas; state in RAM rebuilt from log and checkpoint; link shards re-partitioned | Submissions and rescheduling pause for seconds; running tasks unaffected |
| Store slow (disk fsync p99 up) | WAL fsync and commit latency alerts | Dedicated NVMe, isolate Events, shed low-priority writes ([`reliability`](../reliability/) section 6) | API latency and placement latency rise; tasks unaffected |
| Store quota full | Alarm before the quota; writes rejected after | Compaction and defragmentation; cap object sizes; move history out | Writes fail; this is why the cap is an alarm long before |
| Scheduler bug places tasks badly | Placement-quality SLIs (stranding, spread violations) and canary cell | Roll back scheduler; new policies go through simulator, then one cell ([`reliability`](../reliability/) section 13) | Lower efficiency, possible noisy neighbours |
| Machine dies | Missed polls / lease expiry | Rate-limited reschedule; spread across failure domains limits damage | Tasks on it down for detection + grace + start |
| Rack or zone partitioned from control plane | Many machines missing in one domain | Slow or stop evictions (unhealthy-zone logic); singletons fenced by epoch | Usually none: tasks keep serving |
| Eviction storm from automation | Eviction rate per cell and per job | Budgets, global eviction token bucket, "one failure domain at a time" rule for maintenance | Bounded by budgets |
| Preemption cascade or priority inflation | Preemption rate by band and account | No intra-prod preemption; quota per band; price higher bands | Batch slowed, prod protected |
| Gang reservation never fills | Reservation age | Timeout and release; backfill rules; split huge gangs into blocks | Gang waits; cell not deadlocked |
| Memory overcommit goes wrong (reclaimed memory needed back) | OOM rate by appclass | Kill or throttle non-prod first, never prod (Borg's rule); reduce reclamation aggressiveness | Some batch tasks restart |
| Thundering herd after an outage (all agents reconnect, all tasks pull images) | Agent connection and registry request rates | Master polls agents at its own pace; jittered reconnects; image/package pre-staging | Slower recovery, not a second outage |
| Bad config pushed to all cells | Canary cell health | Cell-by-cell rollout with bake time ([`architecture/cells.hpp`](../architecture/cells.hpp)) | One cell, not the region |

---

## 9. Security, privacy and abuse

- **The scheduler is a privilege boundary.** Whoever can submit a task with host networking, host
  paths or privileged mode owns the machine and every co-located tenant. Admission policies deny these
  except for allow-listed system accounts; sandboxed runtimes (gVisor-like, microVMs) for untrusted
  code ([`28-ci-cd-platform.md`](28-ci-cd-platform.md) has the same problem).
- **Agent identity.** Agents authenticate with per-machine certificates; an agent may read only its own
  assignments and secrets (Kubernetes' node authorizer does this); a compromised machine cannot read
  the cell.
- **Secrets** are delivered to the task at start, scoped to the job identity, never stored in the job
  spec ([`security`](../security/)).
- **Noisy neighbours** are a security issue too (side channels, resource exhaustion): cgroup limits,
  CPU isolation for latency-sensitive tasks (Borg sparingly uses cpusets for tight-latency
  applications), and placement anti-affinity between tenants who must not share hardware.
- **Quota and priority abuse.** Users label everything "production"; make higher bands cost more
  (Borg prices higher-priority quota higher) and charge back by reservation, not usage.
- **API abuse and self-DoS.** Per-identity rate limits and fair queuing on the API; the OpenAI 2024
  outage was a well-meaning internal client, not an attacker.
- **Audit.** Every mutation with identity and revision goes to the event archive; it doubles as the
  replay input for the simulator.

---

## 10. Observability and SLOs

| SLI | SLO | Why |
|---|---|---|
| Placement latency (submit → running, excluding package fetch), per band | Prod p99 ≤ 5 s; batch p99 ≤ 60 s, when capacity exists | Deploys and autoscaling wait on it |
| Pending time by reason (no quota, infeasible, no capacity, gang waiting) | Prod pending for capacity reasons ≤ 0.1% of task-minutes | "Pending" is four different problems |
| Mutating API latency | p99 ≤ 1 s per resource and verb (the Kubernetes official SLO) | Controllers and humans block on it |
| Evictions per task-week, by cause (preemption, failure, maintenance, out of resources) and band | Prod ≤ 1 per task-week from voluntary causes | Borg tracks eviction rates by cause in exactly this unit |
| Budget violations | 0 voluntary | A violated budget is an outage someone caused on purpose |
| Allocation vs usage per resource; stranded resources | Allocation ≥ 85%, CPU usage ≥ 55%, stranded < 5% | The money (section 11) |
| Scheduler busyness and conflict rate | Busyness < 50% at peak; conflict < 5% | Headroom for bursts; early warning of contention |
| Store WAL fsync p99, commit latency, DB size vs quota | fsync p99 < 10 ms; size < 50% of quota | Store latency is API latency |
| Control-plane availability | 99.99% | Measured as successful submits and reschedules, not process uptime |

Dashboards: one per cell (placement funnel: submitted → admitted → placed → running; pending by
reason; utilization stack of usage, reservation, allocation, capacity), one per account (quota,
borrowed, preempted), one for the control plane (store, scheduler busyness, link-shard poll
latency). Burn-rate alerts on placement latency and API availability
([`observability`](../observability/) sections 11–12). Every pending prod job exposes "why": the last
scheduling attempt's reasons per equivalence class ("no machine with 64 GiB free in 3,127 scored;
2,904 failed the kernel constraint").

---

## 11. Cost

Canonical prices from [`README.md`](README.md) section 5 and section 2 above: \$896/month per 64 vCPU /
256 GiB machine on a 3-year commitment, \$2.50 per GPU-hour, object storage \$0.023/GB-month.

| Item | Arithmetic | Monthly per cell |
|---|---|---|
| General machines | 10,000 × \$896 | ≈ \$9.0M |
| GPU nodes | 2,048 GPUs × \$2.50 × 730 h | ≈ \$3.7M |
| Control plane (5 master replicas, 3 schedulers, 5 store nodes, link shards co-located) | ~15 machines × \$896 | ≈ \$13k |
| Usage metrics (25,600 samples/s) | ~20 machines × \$896 | ≈ \$18k |
| Event archive (~1 KB × 650 events/s × 2.6M s ≈ 1.7 TB/month, kept 1 year ≈ 20 TB) | 20,000 GB × \$0.023 | ≈ \$0.5k |
| **Total** | | **≈ \$12.7M**, control plane ≈ 0.25% |

The levers on a running fleet, in order of size (all on the \$9.0M CPU fleet): co-location
(\$1.8–2.7M) ≳ right-sizing (\$1.6M) > reclamation (~\$0.8M) > packing (\$0.27–0.45M).
They are not additive: co-location's saving is realized mostly through reclamation, and
right-sizing shrinks the slack both feed on, so apply them in sequence (right-size, then co-locate
and reclaim) and price each on what the previous one left. The figures above mix bases:
co-location and right-sizing are priced on today's fleet, reclamation after right-sizing (on today's
fleet it would be ~\$2.5M, ~2,760 idle machines, close to co-location's figure because it is mostly
the same saving). In sequence: right-sizing \$1.6M, then ~\$0.8M for co-location plus reclamation
together, then packing.

1. **Co-locate prod and batch.** Borg estimates segregated cells would need 20–30% more machines in the
   median cell: \$1.8–2.7M/month avoided.
2. **Right-size requests** (vertical autoscaling). The relative slack is $s$ = (limit − usage) ÷ limit, so
   usage $U$ needs a limit $U/(1-s)$: $1/(1-0.46) = 1.85U$ versus $1/(1-0.23) = 1.30U$, i.e. 30% less reserved for the same
   usage. If services reserve 60% of the cell (6,000 machines), that frees ~1,800 machines ≈
   **\$1.6M/month**.
3. **Reclaim the remaining slack for batch.** Borg runs about 20% of its workload in reclaimed resources
   in the median cell; prod is scheduled on limits, batch on estimated reservations, and batch is killed
   or throttled first if the estimate was wrong. After right-sizing, services reserve ~4,200
   machines with 23% slack, ~970 machines reserved but idle; reclaiming most of it (~900 machines)
   for batch is worth ≈ **\$0.8M/month**.
4. **Packing quality.** 3–5% over best fit: \$270–450k/month.
5. **Fine-grained shapes** (not ranked: already assumed in the baseline, a design-time choice rather
   than a lever on a running fleet). Bucketing requests to power-of-two shapes would need 30–50% more
   machines in Borg's experiment, a cost you only pay if you design it in.

Notice the ranking: **policies about *what* to reserve beat algorithms about *where* to put it.**
Chargeback must follow: bill accounts by reservation (or quota bought), and the incentive to
over-request disappears; bill by usage, and every team asks for the maximum.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | A queue and workers that start containers on free machines | Services and batch with priorities, quota, constraints, gang jobs, budgets | The objective is machines needed for the workload (cell compaction) under SLOs; static stability as a requirement |
| Data & storage | "Store pods in etcd" | Desired state in consensus, liveness and usage out of it; watches and CAS | State budget computed (writes/s, MB, fsync); spec-once layout; event archive feeding a simulator |
| Scaling | Add scheduler replicas | Equivalence classes, sampling, optimistic commits, separate gang scheduler | Busyness and conflict math decide the architecture; cell size chosen from pooling vs blast radius; sharded control plane only when cells cannot grow |
| Failure handling | Reschedule tasks from dead machines | Grace periods, rate-limited eviction, PDBs | Partition-vs-failure ambiguity designed in (zone thresholds, fencing epochs); automation limited to one failure domain at a time |
| Cost / operability | Bin packing | Co-location, preemption, utilization dashboards | Dollar ranking of levers (co-location ≳ right-sizing > reclamation > packing); chargeback by reservation; quota as capacity planning |
| Evolution | Upgrade the scheduler | Plugins and multiple schedulers | Policy changes ship through replay, then one canary cell; GPU, gang and topology as first-class without forking the core |

**Principal-only insights**

- **Measure policies with cell compaction, not average utilization.** Borg compared policies by
  repeatedly removing machines from a replayed real cell until the workload no longer fitted, taking the
  90th percentile over trials. It turns every scheduling debate into "how many machines" and dollars.
  Build the simulator (replaying store checkpoints) before the second policy change; Borg's Fauxmaster
  also answers "how many more of these jobs fit?" and "will this config change evict anything?".
- **Requests are the real input, and they are wrong.** The largest wins come from changing reservations
  (Autopilot's 46% → 23% slack, reclamation) and from co-location, not from a cleverer score. A
  principal asks who sets requests and what they are billed for.
- **The control plane must not be load-bearing for the data plane.** Tasks keep running without the
  master; service discovery, secrets and config must have last-known-good caches on the node. Then a
  control-plane outage is an inconvenience, not the June 2019 or December 2024 kind of day.
- **Ambiguity is the hard part of failure handling.** A missing machine is dead or partitioned, and you
  cannot know which. Design for both: rate limits that shrink as more of a domain disappears, fencing for
  anything that must be single-writer, and a rule that maintenance automation touches one failure domain
  at a time.
- **Do not build** a new consensus store, container runtime or general-purpose orchestrator unless you
  are Google-scale and the product is the scheduler. Build what is specific: placement policy plugins,
  quota and chargeback, the simulator, the drain/maintenance orchestrator, and per-workload schedulers on
  the shared-state commit path. Kubernetes' scheduling framework, Kueue and the PodGroup API exist so you
  do not fork kube-scheduler.

---

## 13. Common mistakes and red flags

- Treating scheduling as one-dimensional ("find a machine with enough CPU") and ignoring stranded memory.
- Putting heartbeats, usage samples or events into the consensus store, then "scaling etcd".
- Strict priority preemption without bands: cascades, starvation and everyone labelling jobs "critical".
- Confusing quota (admission) with fairness (ordering); proposing slots or asset fairness for
  multi-resource sharing.
- Gang jobs placed task by task, or via hoarding without timeouts.
- Rescheduling everything from unreachable machines immediately: a partition becomes a stampede.
- No answer for singletons on a partitioned machine (no leases, no fencing).
- "The scheduler is HA because it has 3 replicas", while the data plane stops when it is down.
- Measuring success by average CPU utilization instead of machines needed, placement latency and
  evictions.
- Disruption budgets missing, or allowed to be zero forever.

---

## 14. Follow-up questions

1. **Why not just run one Kubernetes cluster per 10,000-machine cell?**

   <details><summary>Answer</summary>

   Kubernetes is designed for configurations within 5,000 nodes, 150,000 pods, 300,000 containers and
   110 pods per node; this cell has 10,256 nodes and ~256,000 tasks. The binding constraints are the
   etcd-backed API (every pod object repeats its spec, every status change is a Raft commit) and watch
   fan-out. Options: two or three clusters per cell behind a cell router (simple, loses some pooling),
   or a Borg-style store that keeps specs once per job and liveness out of consensus. Either way, say
   which envelope you are inside and by how much.

   </details>

2. **A prod job has been pending for 20 minutes although the cell is only 70% allocated. Why?**

   <details><summary>Answer</summary>

   Aggregate free capacity says nothing about one machine. Likely causes: stranding (CPU free on
   machines whose memory is full), hard constraints that only a few machines satisfy (architecture,
   kernel, GPU type), spread constraints that cannot be met in the remaining racks, or preemption being
   impossible because the occupants are also prod (no intra-band preemption). The scheduler's per-class
   "why pending" record tells you which. Fixes: defragment with the rescheduler under budgets, relax soft
   constraints, or add capacity of the right shape.

   </details>

3. **How do you stop preemption cascades and priority inflation?**

   <details><summary>Answer</summary>

   Group priorities into bands and forbid preemption within the production band, as Borg does; keep
   fine-grained priorities only inside batch. Price quota by band so "production" costs more, and check
   quota at admission per band, so nobody can run more prod than they bought. Rate-limit preemptions with
   a token bucket and pick victims that minimize lost work and free the right shape.

   </details>

4. **Explain DRF with a two-user example. Why not divide by "total resources"?**

   <details><summary>Answer</summary>

   With 9 CPUs and 18 GB, A's tasks need ⟨1, 4⟩ and B's ⟨3, 1⟩. DRF equalizes dominant shares: A gets 3
   tasks (⟨3 CPU, 12 GB⟩, memory share 2/3), B gets 2 tasks (⟨6 CPU, 2 GB⟩, CPU share 2/3). "Total
   resources" is asset fairness, which the DRF paper shows violates sharing incentive (a user can end up
   worse off than with a static half of the cluster) and bottleneck fairness. DRF is strategy-proof,
   envy-free and Pareto efficient; its one gap is resource monotonicity.

   </details>

5. **Your shared-state schedulers work well, but 1,000-task gang jobs never start. Why, and what do
   you change?**

   <details><summary>Answer</summary>

   An all-or-nothing commit fails if any of its 1,000 machines changed during the decision window; with a
   ~4% per-machine conflict probability, success is about $0.96^{1000} \approx 0$. Admit the gang against
   quota as a whole, then give the gang scheduler an exclusive, expiring lease on a topology block, place
   everything inside it and commit once. Backfill short work into the block while it drains and release
   the lease on timeout so gangs cannot hoard.

   </details>

6. **etcd's p99 commit latency went from 5 ms to 200 ms. What breaks, and what do you do?**

   <details><summary>Answer</summary>

   Every write waits for it: placement commits, status updates, leader-lease renewals of controllers
   (leader churn), and, in Kubernetes, node lease renewals (nodes flap to `Unknown`). Check WAL fsync and
   backend commit latency first: noisy-neighbour disk, network-attached volumes, a defrag or snapshot,
   or an object-size or write-rate spike from one client. Mitigate by throttling the offending client at
   the API (fair queuing), moving Events out, giving etcd dedicated local NVMe, and raising node-health
   grace periods temporarily so slow writes do not become mass evictions.

   </details>

7. **A rack switch fails: 40 machines become unreachable but are actually still running. What happens?**

   <details><summary>Answer</summary>

   After the grace period they are marked down and their tasks rescheduled, rate-limited (0.1 nodes/s in
   Kubernetes: 400 s for 40 machines). Replicated stateless tasks briefly run twice: harmless. Singletons
   must not double-act: the replacement waits for the old lease to expire and every write carries the
   new assignment epoch so storage rejects the old instance. When the switch returns, agents report tasks
   the master no longer assigns, and the master kills them. If the 40 had been 55% of a zone, evictions
   would slow to a near stop instead.

   </details>

8. **You must patch the kernel on all 10,000 machines this week. How?**

   <details><summary>Answer</summary>

   10,000 machines in 5 days is ~83 per hour: drain in waves, one failure domain at a time (never two
   racks of the same service's spread domain at once), cell by cell with a canary rack first. Drains go
   through the eviction API, so budgets pace them; quorum services get leader-last ordering. Pre-stage
   packages on target machines so replacements start fast, watch eviction rate and budget-blocked drains,
   and escalate drains blocked for hours. The Google 2019 incident is the counter-example: maintenance that
   could hit multiple locations at once.

   </details>

9. **Average CPU usage is 35%. How do you get to 55%?**

   <details><summary>Answer</summary>

   Find where the gap is: requested-but-unused (slack) or unallocated. For slack, right-size requests with a
   vertical autoscaler (Autopilot halved relative slack) and reclaim the rest for batch, scheduling prod on
   limits and batch on estimates. For unallocated capacity, co-locate batch with services instead of
   separate pools, fill with preemptible work and fix stranding in the score. Then make it stick:
   chargeback on reservation and a cell-compaction number per quarter.

   </details>

10. **How do you evaluate a new scoring policy before it touches production?**

    <details><summary>Answer</summary>

    Replay real cell checkpoints in a simulator that runs the production scheduler code with stubbed agents
    (Borg's Fauxmaster), and compute cell compaction: the smallest cell the workload still fits in, 90th
    percentile over randomized trials. Also measure placement latency, preemptions and spread violations.
    Then ship to one canary cell behind a flag with the same SLIs, and compare against a control cell.

    </details>

11. **The horizontal autoscaler, the vertical autoscaler and the cluster autoscaler oscillate. Why?**

    <details><summary>Answer</summary>

    They act on the same signal at different speeds: the vertical one lowers requests, the cluster one sees
    low requested utilization and removes nodes (below 50% for 10 minutes by default), then a traffic spike
    makes the horizontal one add tasks that do not fit, so nodes come back minutes later. Fix with ordering
    and damping: vertical changes applied at restart and rate-limited, cluster scale-down with a headroom
    floor and budgets, horizontal cool-down longer than startup time, and capacity driven by forecast plus
    pending work.

    </details>

12. **Two-level scheduling sounds flexible. Why did Google build Omega instead of Mesos-style offers?**

    <details><summary>Answer</summary>

    Offers are pessimistic: a framework sees only what it was offered, so it cannot preempt, cannot see
    global state, and must hoard resources to gang-schedule, which wastes them and can deadlock. The Omega
    paper argues offers work well when tasks are short and jobs small relative to the cluster, and that
    Google's workloads, especially long-running service jobs, have neither property. Shared state gives
    every scheduler the full cell and resolves conflicts optimistically; the paper found interference low
    in real-world settings, with incremental transactions as the default.

    </details>

### Variants to practice

1. **The workload is a serverless platform: 50,000 function invocations per second, each running 100 ms to 10 s, on the same 10,000-machine cell.**

   <details><summary>What changes</summary>

   Placement must take about a millisecond, so a central scheduler with a consensus write per placement is
   impossible: 50,000 writes/s alone exceeds the store's budget. The decision that flips is centralization:
   the cell scheduler allocates long-lived worker *sandboxes* (warm pools) per tenant, and a distributed
   front end places invocations onto warm sandboxes with Sparrow-style sampling (probe two, pick the less
   loaded). Fairness and quota move to admission at the front end (per-tenant token buckets from
   [`reliability`](../reliability/)). Cold starts become the latency SLO, so the pool-sizing forecast is the
   new capacity problem.

   </details>

2. **The fleet becomes 80% GPUs for LLM training and inference.**

   <details><summary>What changes</summary>

   Gangs and topology become the default instead of the exception: a training job wants whole NVLink
   domains and pods, and preemption costs a checkpoint and a restart of thousands of GPUs, so victim
   selection is about topology-complete blocks and work since the last checkpoint
   ([`31-ml-training-platform.md`](31-ml-training-platform.md)). Inference services want spread and fast
   scale-out against KV-cache memory ([`24-llm-serving-platform.md`](24-llm-serving-platform.md)), which
   argues for separate pools with preemptible lending between them. Utilization is measured in goodput,
   not allocation, and a 1% gain is worth far more per machine than on CPUs.

   </details>

3. **One control plane must manage a whole region of 500,000 machines and move jobs between data centers transparently.**

   <details><summary>What changes</summary>

   One consensus group and one scheduler cannot hold it, but federating independent clusters loses
   pooling and makes moves manual. Twine's answer is to shard schedulers by entitlement (quota), assign new
   entitlements to the least-loaded shard, and let shards migrate, while a regional allocator tracks which
   machine belongs to which entitlement. Cross-shard operations (moving an entitlement, global
   maintenance) need careful protocols, and the blast radius of a bad scheduler push becomes a shard rather
   than a cell, so rollouts go shard by shard.

   </details>

4. **The company runs entirely in a public cloud on autoscaled nodes, a third of them spot instances with a 2-minute reclaim notice.**

   <details><summary>What changes</summary>

   Capacity is no longer fixed, so "where to place" merges with "what to buy": the cluster autoscaler
   chooses instance types and zones, and bin packing (`MostAllocated`) matters because empty nodes can be
   returned. Spot reclaims are involuntary disruptions arriving in correlated bursts per instance type and
   zone, so spread across instance families and zones replaces spread across racks, and only work that can
   checkpoint inside 2 minutes runs on spot. Preemption policy becomes a price question: on-demand capacity
   for prod quota, spot for batch, with budgets enforced by the drain path on reclaim notices.

   </details>

---

## 15. Real-world references

- **Google Borg:** Verma, Pedrosa, Korupolu, Oppenheimer, Tune and Wilkes, *Large-scale cluster
  management at Google with Borg*, EuroSys 2015: every Borg number in this doc (cells, Borgmaster
  replication and availability, scheduler scalability tricks, packing, priority bands, quota,
  reclamation, segregation and bucketing costs, cell compaction, Fauxmaster, task startup), plus the
  lessons that shaped Kubernetes (labels instead of jobs, an IP per pod, pods as allocs).
- **Google Omega:** Schwarzkopf, Konwinski, Abd-El-Malek and Wilkes, *Omega: flexible, scalable
  schedulers for large compute clusters*, EuroSys 2013: the monolithic / two-level / shared-state
  taxonomy; optimistic concurrency over shared cell state; incremental vs all-or-nothing transactions;
  more than 80% of jobs are batch while 55–80% of resources go to services.
- **Kubernetes lineage:** Burns, Grant, Oppenheimer, Brewer and Wilkes, *Borg, Omega, and Kubernetes*,
  ACM Queue, 2016. Kubernetes documentation: *Considerations for large clusters* (5,000 nodes,
  150,000 pods, 110 pods per node), *Scheduler Performance Tuning* (`percentageOfNodesToScore`), *Pod
  Priority and Preemption*, *Disruptions* (PodDisruptionBudget), *Nodes* (Lease heartbeats,
  eviction rate limits), *Gang Scheduling* (PodGroup API); the SIG Scalability SLOs; the Cluster
  Autoscaler FAQ.
- **Apache Mesos:** Hindman, Konwinski, Zaharia, Ghodsi, Joseph, Katz, Shenker and Stoica, *Mesos: A
  Platform for Fine-Grained Resource Sharing in the Data Center*, NSDI 2011: resource offers, pluggable
  allocation (fair sharing or priority), soft-state master with ZooKeeper failover, scaling to 50,000
  emulated nodes, delay scheduling for locality.
- **DRF:** Ghodsi, Zaharia, Hindman, Konwinski, Shenker and Stoica, *Dominant Resource Fairness: Fair
  Allocation of Multiple Resource Types*, NSDI 2011.
- **Meta Twine:** Tang et al., *Twine: A Unified Cluster Management System for Shared Infrastructure*,
  OSDI 2020: one control plane per region designed for one million machines, schedulers sharded by
  entitlement, the TaskControl API for application-aware lifecycle operations, host profiles.
- **Google Autopilot:** Rzadca et al., *Autopilot: Workload Autoscaling at Google*, EuroSys 2020: slack
  23% vs 46% for manually managed jobs; 10x fewer jobs severely affected by OOMs.
- **Other schedulers worth knowing:** Isard et al., *Quincy*, SOSP 2009 (flow-based fair scheduling);
  Zaharia et al., *Delay Scheduling*, EuroSys 2010; Vavilapalli et al., *Apache Hadoop YARN*, SoCC 2013;
  Ousterhout et al., *Sparrow: Distributed, Low Latency Scheduling*, SOSP 2013; Grandl et al.,
  *Multi-resource Packing for Cluster Schedulers* (Tetris), SIGCOMM 2014; Boutin et al., *Apollo*,
  OSDI 2014; Gog et al., *Firmament: Fast, Centralized Cluster Scheduling at Scale*, OSDI 2016; Tirmazi
  et al., *Borg: the Next Generation*, EuroSys 2020 (the 2019 Borg trace).
- **State store:** etcd documentation (performance benchmarks, request-size and storage-quota limits,
  tuning); the [`consensus`](../consensus/) case study "etcd in Kubernetes".
- **Outages:** Google Cloud, *Google Cloud Networking Incident #19009*, June 2019
  ([`../case_studies/postmortems.md`](../case_studies/postmortems.md) incident 9); OpenAI, *API, ChatGPT
  & Sora Facing Issues* postmortem, December 2024 (telemetry service overwhelmed Kubernetes API servers;
  DNS-based discovery coupled the data plane to the control plane).
- **In this repo:** Raft in [`consensus/raft.hpp`](../consensus/raft.hpp); leases and fencing tokens in
  [`consensus/lock.hpp`](../consensus/lock.hpp); token buckets in
  [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp); shuffle sharding in
  [`reliability/shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp); cells and blast radius in
  [`architecture/cells.hpp`](../architecture/cells.hpp); fleet sizing, spares and procurement in
  [`principal/capacity.hpp`](../principal/capacity.hpp); M/M/c pooling in
  [`estimation/queue_sim.hpp`](../estimation/queue_sim.hpp) (`erlang_c`). The Borg row in
  [`../papers/README.md`](../papers/README.md) asks you to add cell compaction to `capacity.hpp`.
