# Design a large-scale ML training platform (GPU cluster)

> **Asked at:** OpenAI/Anthropic-like labs, Google DeepMind, Meta, Microsoft, NVIDIA, xAI-like labs, Databricks/MosaicML, GPU cloud providers · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`reliability`](../reliability/), [`blob_storage`](../blob_storage/), [`consensus`](../consensus/), [`observability`](../observability/), [`estimation`](../estimation/), [`networking`](../networking/)
> **Prerequisite reading:** the companion ML repo's [distributed module](https://github.com/aman1117/ml/tree/main/distributed) sections 4, 7, 9–11, 13 and 16 (memory anatomy, ring all-reduce, ZeRO/FSDP, tensor and pipeline parallelism, 3D layouts, failure modes); [`estimation`](../estimation/) sections 10.4 and 12 (MTTF/MTTR, capacity); [`blob_storage`](../blob_storage/) sections 10–11 (multipart uploads, conditional writes); [`consensus`](../consensus/) section 13 (leases and fencing)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

The companion ML repo builds the **math of one training job**: 16 bytes per parameter, the ring
all-reduce, ZeRO, tensor and pipeline parallelism, MFU. This interview is about the **platform
under thousands of such jobs**: who gets which GPUs, how a 16,384-GPU job is placed so that its
chattiest traffic never leaves an NVLink domain, how often it checkpoints when something breaks
every three hours, how it restarts in minutes instead of an hour, and how you prove that the money
turned into model FLOPs. The unit of everything is **goodput-weighted GPU-hours**, not jobs.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: fleet size, one frontier run vs many teams, hardware, preemption, SLOs | You separate the flagship run from the research long tail |
| 5–12 | Estimates: FLOPs → GPU-days, memory per GPU, all-reduce bytes, MTBF, checkpoint size | Ring all-reduce math, failure rate scaling with N |
| 12–17 | API (job spec with topology), data model (inventory, quotas, checkpoints) | Gang semantics and topology in the API |
| 17–25 | High-level design: scheduler, job controller, node agents, health, checkpoint and data services | Control plane vs data plane; nothing in the training step path |
| 25–40 | Deep dives: placement, quotas/preemption, checkpoint interval, failure handling and stragglers, data loading | Numbers behind every choice (Young/Daly, bytes per link) |
| 40–45 | Observability (MFU, goodput), cost, evolution | Goodput as the business metric; what not to build |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| How big is the fleet, and how big is the largest job? | One 16k-GPU job and 2,000 one-GPU jobs need different schedulers |
| Which hardware and fabric? | NVLink domain size (8 vs 72 GPUs) and the scale-out fabric decide placement |
| Who are the tenants: one lab, many teams, external customers? | Quotas, fair share, isolation, chargeback |
| Can jobs be preempted? With what notice? | Preemption is only cheap if checkpoints are |
| What is the goodput target for the flagship run? | Drives checkpoint tiering, hot spares and detection time |
| Training data: text tokens or images/video? | Text loading is trivial in bandwidth; multimodal can be the bottleneck |

**Functional requirements**

1. Submit, monitor, cancel and resize jobs from 1 GPU to 16,384 GPUs; containers with a declared
   topology (TP/PP block size) and gang semantics (all ranks start together or none do).
2. Quotas per team with guaranteed capacity, borrowing of idle capacity, priorities, preemption.
3. Automatic failure handling: detect bad nodes, replace them, restart the job from the latest
   checkpoint without a human.
4. Checkpoint service: sharded, asynchronous, atomic commit, retention, resharding on restore.
5. Dataset access with deterministic, resumable ordering; experiment metadata and lineage.
6. Observability: per-job MFU, goodput, step time, per-rank health; per-team utilization and cost.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Flagship goodput | ≥ 90% of allocated GPU-hours advance the model (≥ 95% stretch) | Each point is ~\$0.7M on a \$71M run (section 11) |
| Time to restart after a failure | p50 < 5 min, p99 < 15 min (detection to first new step) | Restart cost multiplies by the failure rate |
| Work lost per failure | ≤ 5 min of training | Checkpoint interval (deep dive 6.3) |
| Fleet allocation | ≥ 90% of healthy GPUs allocated; < 5% idle in gang fragmentation | GPUs are the budget |
| Queue wait | Interactive/debug jobs ≤ 8 GPUs start in < 5 min p95; guaranteed quota honoured within 10 min | Researcher productivity |
| Checkpoint durability | A committed checkpoint is never lost or half-written | A run that cannot resume is lost |

**Out of scope:** the model code and kernels (use Megatron/FSDP-class frameworks), inference
serving ([`24-llm-serving-platform.md`](24-llm-serving-platform.md)), data center construction,
the data-cleaning pipeline that produces tokens (mention it as an upstream producer).

---

## 2. Back-of-the-envelope estimates

**Hardware (vendor datasheets; "≈" marks practical approximations).**

| Component | Spec | Source |
|---|---|---|
| GPU | H100 SXM: 80 GB HBM3, 3.35 TB/s, 989 TFLOP/s dense BF16 (1,979 is the 2:4-sparsity figure), up to 700 W | NVIDIA H100 datasheet |
| Scale-up (NVLink) | 900 GB/s bidirectional per GPU = 450 GB/s each way; 8 GPUs per node through 4 NVSwitches | NVIDIA H100 / DGX H100 datasheets |
| Scale-out | One 400 Gb/s ConnectX-7 NIC per GPU (8 per node) = 50 GB/s per GPU, InfiniBand NDR or RoCE | DGX H100 datasheet |
| Node | 8 × H100, ≈ 10.2 kW max | DGX H100 datasheet |
| Host ↔ GPU | PCIe Gen5 x16 ≈ 64 GB/s each way theoretical, ≈ 50 GB/s practical | PCIe 5.0 spec, approximation |
| Next generation | GB200 NVL72: 72 GPUs in one NVLink domain, 1.8 TB/s NVLink per GPU (bidirectional, so 900 GB/s each way), 130 TB/s total | NVIDIA GB200 NVL72 page |

**Fleet.** 12 pods × 3,072 GPUs = **36,864 GPUs** = 4,608 nodes. A pod is 192 racks of 2 nodes
with full bisection bandwidth inside; pods join through an aggregation layer oversubscribed 1:7
(the layout Meta published for Llama 3's 24k-GPU RoCE clusters). Power: 4,608 × 10.2 kW =
**47 MW** of IT load, ≈ 56 MW at a PUE of 1.2.

**Workload mix (assumed).** One frontier pre-training run on 16,384 GPUs (44%); ~200 concurrent
mid-size jobs (64–2,048 GPUs: fine-tunes, ablations, RL) on ~14,000; ~2,000 small jobs (evals,
debugging, notebooks) on ~3,000; ~3,500 GPUs (~10%) are spares, burn-in and repair. Submissions:
~20,000 jobs/day = 0.23/s. **The control plane is not a throughput problem**; placement quality
and failure handling are.

**The flagship run: compute.** A 405B-parameter dense model on 15T tokens. For each token, a weight
costs one multiplication and one addition in the forward pass (2 FLOPs) and about twice that in the
backward pass (4), so with $N$ parameters and $D$ tokens:

```math
\text{FLOPs} \approx 6 \cdot N \cdot D = 6 \times 4.05 \times 10^{11} \times 1.5 \times 10^{13} = 3.6 \times 10^{25}
```

FLOPs are an amount of work and FLOP/s is a speed, so work ÷ speed = time.
At 40% MFU: 16,384 × 989 × 10¹² × 0.40 = 6.5 × 10¹⁸ FLOP/s → 3.6 × 10²⁵ ÷ 6.5 × 10¹⁸ =
5.6 × 10⁶ s = **65 days of pure compute**; at 90% goodput, **72 days** and 16,384 × 72.3 × 24 =
**28.4M GPU-hours** (Llama 3 405B: 3.8 × 10²⁵ FLOPs in the paper and 30.84M H100-hours on the
Llama 3.1 model card: same order).
The 6N rule ignores attention's $12 \cdot L \cdot s \cdot d$ FLOPs per token ($L$ = 126 layers, $s$ =
8,192 tokens of context, $d$ = 16,384 numbers per token), +8% here; it is folded into the 40%.

**Step.** Global batch 2,048 sequences × 8,192 tokens = 16.8M tokens. FLOPs per step = 6 × 4.05 ×
10¹¹ × 1.68 × 10⁷ = 4.1 × 10¹⁹ → **6.3 s per step**, 2.67M tokens/s for the job.

**Memory per GPU** (ML repo section 4: 16 bytes per parameter for bf16 + fp32 master + Adam).
Model states = 16 × 405B = 6.5 TB. Layout TP = 8 (inside a node), PP = 16, DP = 128 (Llama 3's
published layout): one model replica = 8 × 16 = **128 GPUs = 16 nodes**. With ZeRO-1 over DP:
4 bytes × 405B ÷ 128 + 12 bytes × 405B ÷ 16,384 = 12.7 GB + 0.3 GB ≈ **13 GB** of states per GPU,
leaving room for activations.

**Network bytes per step: why placement matters** (ML repo section 7: a ring all-reduce over $W$ GPUs
sends $\frac{2(W-1)}{W} \times$ bytes per GPU. Each GPU cuts its data into $W$ pieces; $W-1$ steps
around the ring add them up, $W-1$ more hand out the result, and every step moves one piece).

- **TP (inside the node).** Megatron TP does 2 all-reduces per layer forward and 2 backward of the
  activation $s \times h \times 2$ B = 8,192 × 16,384 × 2 = 268 MB. Per layer: 4 × 268 MB × 2 × 7/8 =
  1.88 GB sent per GPU. Each pipeline stage holds 126 ÷ 16 = 7.875 layers on average and runs 16
  micro-batches per
  step: 16 × 7.875 × 1.88 ≈ **237 GB per GPU per step**. Over NVLink (450 GB/s): **0.53 s** (8% of the
  step). Over the 50 GB/s NIC: **4.7 s** (75% of the step), on the critical path. TP must never
  leave the NVLink domain.
- **DP (across nodes and pods).** Gradients of one (TP, PP) shard: 405B ÷ 128 × 2 B = 6.3 GB.
  Ring over 128 replicas: 2 × 127/128 × 6.3 = **12.6 GB per GPU per step** → 0.25 s at 50 GB/s,
  overlapped with the backward pass. The 128 replicas span 5.3 pods; a hierarchical all-reduce
  (reduce-scatter inside the pod over 24 replicas, then a ring across 6 pods on 1/24 of the data)
  sends only 2 × 5/6 × 6.3 GB ÷ 24 = 0.44 GB per GPU across the 1:7 layer: 0.06 s at 50 ÷ 7 GB/s.
- **PP (between stages).** 16 micro-batches × (268 MB forward + 268 MB backward) = 8.6 GB per GPU
  per step: 0.17 s at 50 GB/s, overlapped.

**Failure rate.** Llama 3 saw 419 unexpected interruptions in 54 days on 16,384 GPUs: 7.8 per day,
**MTBF ≈ 3.1 hours** for the job, equivalent to one interruption per ~50,700 GPU-hours (5.8 years
per GPU). The job's MTBF scales as $1/N$ because failure rates add up (two machines that each fail
once in 10 days give a failure every 5 days): 32k GPUs → 1.5 h; 100k GPUs → 30 min. Fleet-wide at
36,864 GPUs: **~17 interruptions per day**, ~17 nodes into repair daily.

**Checkpoint size.** fp32 master + Adam $m$ + $v$ = 12 bytes per parameter (bf16 weights are
derived from the master copy) = 12 × 405B = **4.9 TB**, 297 MB per GPU when every rank writes its
own shard (Llama 3 reports 1 MB to 4 GB per GPU). Writing 4.9 TB to object storage in 100 s needs
49 GB/s aggregate; in 8 MB multipart parts that is 607,500 PUTs, 174 s at an S3-style 3,500 PUT/s
per prefix, so shard keys across prefixes.

**Data.** 2.67M tokens/s × 4 B (uint32 token ids) = **10.7 MB/s** for the whole job, 163 tokens/s
per GPU. Text loading is a correctness problem (exact resume), not a bandwidth problem. Images
change that: 1M images/s × 150 KB = 150 GB/s of reads plus a million JPEG decodes per second.

**So what**

1. **Topology is the first-order performance variable**: TP traffic is 237 GB per GPU per step, 0.5 s
   over NVLink but 4.7 s of a 6.3 s step over the 9x slower NIC. The scheduler's placement unit is the
   **128-GPU replica block** inside one
   pod, with TP inside one node; only DP crosses pods.
2. **Failures are routine, not exceptional**: one every ~3 hours for the flagship, and the rate
   grows with N. Checkpoint cost, detection time and restart time are the goodput budget (6.3, 6.4).
3. **The checkpoint is 4.9 TB** and the storage system, not the GPUs, decides how fast it can be
   written; make the blocking part a copy to host memory and the upload asynchronous.
4. **The control plane is tiny** (0.23 submissions/s); one replicated scheduler with a global view
   beats a distributed one.
5. **Every 1% of goodput on the flagship is ~\$0.7M** (28.4M GPU-hours × \$2.50 × 1%).

---

## 3. API design

```http
POST /v1/jobs
Authorization: Bearer <team token>
Idempotency-Key: 2b7e9c1a-...
{
  "name": "flagship-405b-pretrain",
  "project": "frontier", "queue": "pretrain", "priority": "production",
  "image": "registry/train:2026.11.03@sha256:9f1c...",
  "command": ["./train", "--config", "405b.yaml"],
  "resources": {
    "gpu_type": "H100-80GB", "gpus": 16384,
    "topology": {"block_gpus": 128, "block_scope": "pod", "node_gpus": 8,
                 "dp_scope": "any_pod", "rail_aligned": true},
    "hot_spare_nodes": 32
  },
  "preemptible": false, "max_runtime_hours": 2400,
  "checkpoint": {"uri": "s3://ckpt-frontier/run-42/", "fast_interval": "auto",
                 "persistent_interval_minutes": 30, "keep_last": 3, "keep_every_hours": 6},
  "restart_policy": {"max_restarts": 2000, "max_restarts_per_hour": 6},
  "data": {"dataset": "tokens/mix-v7", "seed": 1234}
}

202 Accepted
{"job_id": "job_01JD7...", "state": "QUEUED", "gang_size_nodes": 2048,
 "estimated_start": "2026-11-19T06:00:00Z", "quota": {"guaranteed_gpus": 16384, "borrowed": 0}}
```

- **Gang and topology in the spec.** `block_gpus: 128, block_scope: pod` means "128 replica blocks,
  each of 16 nodes inside one pod"; the scheduler never starts a partial gang.
- **Job state:** `GET /v1/jobs/{id}` → `QUEUED | PLACING | RUNNING | RESTARTING | PREEMPTING |
  SUCCEEDED | FAILED`, plus `restarts`, `last_checkpoint_step`, `goodput_24h`, `mfu_1h`.
- **Lifecycle:** `POST /v1/jobs/{id}:cancel`, `:preempt {"grace_seconds": 120}`,
  `:resize {"gpus": 8192}` (elastic jobs only: restart with resharding).
- **Node agent → controller (gRPC, every 10 s):**
  `Heartbeat{node_id, job_id, epoch, ranks: [{rank, step, step_ms, nccl_wait_ms, xid_errors}]}`.
- **Checkpoint commit:** ranks write `run-42/step_000184000/rank_04711.distcp`; the coordinator
  writes `run-42/step_000184000/MANIFEST.json` **last**, with `If-None-Match: *`. A checkpoint
  without a manifest does not exist, so a crash mid-write never produces a half checkpoint
  (the conditional write of [`blob_storage`](../blob_storage/) section 11).
- **Errors:** `400` impossible topology (e.g. 72-GPU block on 8-GPU nodes), `403` quota exceeded
  for non-preemptible work, `409` duplicate idempotency key with a different body.

---

## 4. Data model and storage choice

```text
nodes        (SQL)  node_id PK, pod, rack, rail_group, gpu_type, state ENUM(healthy, allocated,
                    draining, cordoned, burn_in, repair), health_score, last_dcgm_at, xid_count_7d
jobs         (SQL)  job_id PK, team, queue, priority, spec JSON, state, epoch, created_at
allocations  (SQL)  job_id, epoch, node_id, block_id, rank_base     PK (job_id, epoch, node_id)
quotas       (SQL)  team, gpu_type, guaranteed, max_borrow, fair_share_weight, usage_decayed
checkpoints  (SQL)  job_id, step, tier ENUM(memory, persistent), manifest_uri, bytes, committed_at,
                    data_cursor, rng_state_uri
events       (log)  job/node lifecycle events, preemptions, failures with cause   (audit, MTBF)
rank_metrics (TSDB) job_id, rank, step, step_ms, nccl_wait_ms, tflops, gpu_temp, ...  (10 s)
blobs     (object)  checkpoints, datasets (pre-tokenized shards), logs, profiles
```

| Access pattern | Rate | Key | Store |
|---|---|---|---|
| Find free nodes by pod/rack/rail for placement | Each scheduling cycle (1–5 s) | `(state, pod, rack)` | Scheduler's in-memory model, rebuilt from SQL |
| Record allocation for a job epoch | ~0.3/s, bursts on restarts | `(job_id, epoch)` | SQL transaction, fenced by scheduler term |
| Node heartbeats | 4,608 nodes ÷ 10 s = 460/s | `node_id` | Controller memory; state changes to SQL |
| Per-rank step metrics | 36,864 GPUs × ~20 series ÷ 10 s = 74k samples/s | `(job, rank)` | TSDB |
| Latest committed checkpoint | On every restart | `(job_id, max step)` | SQL + manifest in object store |
| Usage and chargeback | Hourly batch | `(team, hour)` | Events → OLAP |

**Why a single SQL database (Postgres-class, synchronously replicated) and not a distributed
store:** the control plane writes ~1 row/s on average and a few thousand per restart; it needs
transactions (an allocation must not double-book a node) more than scale. The **scheduler is a
single active leader** elected through a lease in etcd ([`consensus`](../consensus/) section 12);
every allocation carries the leader's term as a **fencing token**, and node agents refuse an
allocation with a term lower than the last they accepted ([`consensus`](../consensus/) section 13,
[`consensus/lock.hpp`](../consensus/lock.hpp)). A paused ex-leader therefore cannot double-book GPUs.

---

## 5. High-level design

```mermaid
flowchart LR
    Users["Researchers<br/>CLI, SDK, notebooks"] --> API["Job API<br/>auth, quotas, validation"]
    API --> DB["Control DB<br/>jobs, nodes, quotas, checkpoints"]
    Sched["Scheduler leader<br/>gang, topology, fair share, preemption"] --> DB
    Etcd["etcd<br/>leader lease, rendezvous"] --> Sched
    Sched -->|"allocation, fenced by term"| Ctrl["Job controller<br/>one per job"]
    Ctrl -->|"launch ranks"| Agents["Node agents<br/>on 4,608 GPU nodes"]
    Agents -->|"heartbeats, per-rank step times"| Ctrl
    Agents --> Health["Health service<br/>DCGM, XID, NIC, burn-in"]
    Health -->|"cordon, repair, return"| DB
    Ctrl -->|"replace node from hot spares"| Sched
    Agents -->|"async sharded checkpoints"| Ckpt["Checkpoint tier<br/>peer host RAM, then object store"]
    Data["Dataset store<br/>pre-tokenized shards"] -->|"streaming, prefetch"| Agents
    Agents -->|"metrics, profiles"| Obs["Telemetry<br/>TSDB, MFU, goodput"]
    Obs --> Ctrl
    Repair["Repair workflow<br/>diagnose, RMA, burn-in"] --> DB
```

- **Job API** validates the spec (topology must be satisfiable on this hardware), checks quota and
  writes the job row.
- **Scheduler (single leader)** runs a cycle every few seconds: orders queues by priority and fair
  share, finds topology-feasible placements for whole gangs, makes reservations for large jobs,
  backfills small ones, and chooses preemption victims (6.1, 6.2).
- **Job controller** owns one running job: launches ranks through node agents, runs rendezvous,
  watches heartbeats, decides when to restart, and asks the scheduler for replacement nodes.
- **Node agents** start containers, expose GPU/NIC health, report per-rank step times, and stage
  checkpoint shards from host memory to storage.
- **Health service** runs pre-flight and periodic diagnostics (DCGM, NCCL bandwidth tests, burn-in),
  ingests XID and ECC events, and moves nodes between `healthy`, `cordoned` and `repair`.
- **Checkpoint tier**: a fast tier (host RAM of the node and a peer) and a persistent tier
  (object storage) with manifest commits (6.3).
- **Nothing in the control plane is on the training step's path.** If the scheduler, API or DB is
  down, running jobs keep stepping and checkpointing; only new placements and restarts wait
  (static stability, [`reliability`](../reliability/) section 14).

**Critical path 1: starting a 16,384-GPU gang**

```mermaid
sequenceDiagram
    participant U as Researcher
    participant A as Job API
    participant S as Scheduler leader
    participant C as Job controller
    participant N as Node agents x 2,048
    participant O as Object store
    U->>A: POST job, 16,384 GPUs, block 128 in pod
    A->>S: enqueue, guaranteed quota ok
    S->>S: reserve 128 blocks in 6 pods, drain, backfill short jobs only
    S->>C: allocation epoch 1, fencing term 57
    C->>N: launch containers, image pre-pulled
    N->>N: pre-flight: DCGM quick test, NVLink and NIC check
    N->>C: ready
    C->>N: rendezvous, NCCL init, all-reduce bandwidth probe
    N->>O: read latest MANIFEST, then own shards in parallel
    N->>C: step 1 done, 6.3 s
    C->>A: RUNNING
```

**Critical path 2: a GPU dies at step 184,210**

```mermaid
sequenceDiagram
    participant N as Node agents
    participant C as Job controller
    participant H as Health service
    participant S as Scheduler leader
    participant M as Peer host RAM
    N->>C: rank 4711 XID 79, GPU fell off the bus
    C->>N: abort all ranks of epoch 3
    C->>H: cordon node r42-n1, diagnose
    C->>S: replace 1 node in pod 3, same rail group
    S-->>C: hot spare r57-n0, epoch 4
    C->>N: relaunch, NCCL init on 2,048 nodes
    N->>M: load step 184,200 shards from own or peer RAM
    N->>C: step 184,201, about 3 to 5 min after the fault
```

Lost work: steps since the last fast checkpoint (≤ 4 min) plus detection and restart (~3–5 min).
If the dead node's RAM copy and its peer are both gone, ranks load from the persistent tier
(≤ 30 min older).

---

## 6. Deep dives

### 6.1 Gang scheduling and topology-aware placement

A training job is useless until all of its ranks exist (the NCCL communicator needs every rank),
and fast only if each kind of traffic lands on a link that can carry it (section 2: TP needs NVLink,
PP needs a full-bisection pod, DP tolerates the 1:7 aggregation layer).

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Per-pod scheduling (Kubernetes default) | Place each pod/rank independently | Simple, high fill | Partial gangs hold GPUs idle; two half-placed jobs deadlock | Never for multi-node training |
| Gang, topology-blind | All-or-nothing, any free nodes | No deadlock | TP/PP spread across racks and pods; 9x slower TP if it leaves the node | Small jobs ≤ 1 node |
| Gang + hierarchical topology packing | Place the job as blocks: node (NVLink) → rack/leaf → pod; only DP spans pods; rail-aligned NIC ranks | Traffic on the right links; predictable MFU | Fragmentation: needs contiguous blocks | **Default for multi-node** |
| Topology-adaptive job | Job reads its placement and picks TP/PP/DP and collective algorithms to fit | Uses odd-shaped holes | Framework support, run-to-run variance | Elastic and research jobs |

**Choice:** gang + hierarchical packing, with the block as the scheduling unit. The flagship's 128
blocks (16 nodes each) are packed 24 per pod into 5 full pods plus 8 blocks in a sixth; ranks are
numbered so that a DP ring's neighbours sit on the same rail (GPU *i* of every node hangs off rail
switch *i*), and NCCL's hierarchical all-reduce keeps cross-pod traffic to 0.44 GB per GPU per step.
Small jobs (≤ 8 GPUs) are bin-packed onto partially used nodes in pods reserved for them, so they do
not punch holes in pods the big jobs need. Kubernetes shops get gang semantics from Kueue or
Volcano; HPC shops from Slurm's topology plugin.

**Fragmentation and starvation.** At 85% allocation, free nodes are scattered; a 2,048-GPU job
(256 nodes inside one pod) may never find a hole. The scheduler makes a **reservation**: it picks
the pod whose running jobs end soonest (by `max_runtime`), stops placing new long jobs there, and
**backfills** only jobs whose runtime limit ends before the reservation starts (Slurm-style
backfill). Runtime limits must be enforced, or backfill becomes a lie. Measure the cost: GPUs held
idle by reservations ÷ fleet; at 5% of 36,864 GPUs that is 1,840 GPUs ≈ \$3.4M/month, which is why
preemptible filler work matters (6.2).

**Next-generation hardware changes the unit, not the method:** with GB200 NVL72 the NVLink domain is
a 72-GPU rack (900 GB/s each way per GPU, 18x the 50 GB/s NIC), so the block becomes "a TP×EP group inside one
rack" and a single failed GPU affects the placement of a 72-GPU domain (variant 1).

### 6.2 Quotas, fair share and preemption

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Static partitions per team | Team A owns pods 1–4 | Isolation, simple | Idle partitions while others queue; utilization 50–70% | Hard contractual isolation |
| Strict priority | Higher class always first | Simple | Starvation of research; gaming of priority labels | Combined with quotas only |
| Guaranteed quota + borrowing + preemption | Each team has a guaranteed GPU count; idle quota is lent as preemptible capacity and reclaimed with a grace period | High utilization with guarantees | Needs cheap checkpoints and good victim selection | **Default** |
| Fair share with decayed usage | Priority = weight ÷ recent usage (half-life ~7 days) within a class | Fairness across teams over time | Hard to explain when a job waits | Inside the research class |
| Internal market / budgets | Teams spend GPU-hour budgets; price varies with demand | Exposes cost | Complex; gameable | Very large orgs, later |

**Choice:** classes (production pretrain > scheduled fine-tunes > research > opportunistic), a
guaranteed quota per team per GPU type, borrowing of idle capacity as **preemptible** work,
decayed-usage fair share among research teams, and an opportunistic class that fills reservation
holes and any idle GPU.

**Preemption mechanics.** The victim gets `SIGTERM` with a 120 s grace period: it finishes the
current step (6.3 s), takes a fast checkpoint (~2 s blocking) and exits; the upload continues from
host memory. Victim selection minimizes wasted work: score = GPUs × (time since last checkpoint +
restart cost) and **only victims whose release completes the needed topology count**: freeing 128
GPUs scattered over 16 pods does not create one 16-node block. Preempting a 1,024-GPU job costs
roughly (2 s checkpoint + 5 min restart later) × 1,024 GPUs ≈ 86 GPU-hours ≈ \$215 at \$2.50/hour:
cheap enough to do hourly, which is what makes borrowing safe.

**Fair share math.** Team weights 3:1, recent usage 6,000 vs 1,000 GPU-days: shares 3/6,000 = 0.0005
vs 1/1,000 = 0.001, so the second team's next job goes first despite its lower weight. With a half-life
of ~7 days, usage from $t$ days ago counts $2^{-t/7}$ of its size: a quarter after two weeks, so a big
run is soon forgiven.

**Rate-limit the scheduler itself.** A burst of 1,000 preemptions and re-placements thrashes the
storage tier (1,000 checkpoint uploads) and the image registry; cap preemptions per minute and
pre-pull images (the token bucket of [`reliability`](../reliability/) section 8).

### 6.3 Checkpointing: size, frequency and tiers

**The math (Young 1974, Daly 2006).** With job MTBF $M$ and blocking checkpoint cost $C$, the
interval $\tau$ that minimizes lost time is

```math
\tau_{\text{opt}} \approx \sqrt{2 \cdot M \cdot C}, \qquad
\text{waste} \approx \frac{C}{\tau} + \frac{\tau}{2M} + \frac{R + D}{M}
```

where $C/\tau$ is time spent checkpointing, $\tau/2M$ the expected recomputation after a failure
(half an interval on average: a failure is equally likely at any moment between two saves), and
$(R + D)/M$ the restart and detection time per failure. Adding the three shares is an approximation,
good while the total is small. Try it with $M$ = 100 min and $C$ = 2 min: an interval of 10 min wastes
20% + 5%, one of 40 min 5% + 20%, and one of 20 min 10% + 10%, the least. The best interval makes the
first two terms equal: $C/\tau = \tau/2M$ gives $\tau = \sqrt{2MC}$, and together they cost
$\sqrt{2C/M}$. Daly's higher-order correction subtracts $C$
from $\tau$ (negligible here).

With $M$ = 3.1 h = 11,135 s:

| Design | $C$ (blocking) | $\tau_{\text{opt}}$ | $\sqrt{2C/M}$ | $R + D$ | $(R+D)/M$ | Total waste | Goodput |
|---|---|---|---|---|---|---|---|
| Synchronous write of 4.9 TB to object store, default NCCL timeout | 60 s | 19 min | 10.4% | 10 min + 10 min | 10.8% | ~21% | ~79% |
| Async: copy to host RAM, upload in background | 2 s | 3.5 min | 1.9% | 10 min + 10 min | 10.8% | ~13% | ~87% |
| Async + peer-RAM copy + hot spares + 1 min hang detection | 2 s | 3.5 min | 1.9% | 2 min + 1 min | 1.6% | ~3.5% | **~96%** |

On the 65 compute-days of the flagship, 79% → 96% goodput shortens the run from 82 to 68 days and
saves 14 days × 16,384 GPUs × 24 h × \$2.50 ≈ **\$14M**. (In the last row $R$ = 2 min is the
restart budget of 6.4 *excluding* detection; that budget's ~3 min total already contains the
1 min of detection, so count it once: $R + D$ = 3 min, not 3 + 1.) Note what the table says: after the
checkpoint is made asynchronous (row 2), **restart and detection time dominate** (10.8% against
1.9%), so the next dollar goes
into hot spares and hang detection, not faster storage.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Synchronous full checkpoint | All ranks stop, write shards to storage, resume | Simple, consistent | Blocking time = storage bandwidth; 60 s+ at 4.9 TB | Small jobs |
| Asynchronous sharded (e.g. PyTorch DCP async) | Snapshot GPU → pinned host memory (~2 s), upload in background, manifest last | Blocking cost ≈ PCIe copy | Host RAM per node (2.4 GB per node here, fine); upload must finish before the next one | **Default** |
| In-memory replicated (Gemini 1.0 style) | Keep the state in host RAM of the node and a peer (or recover from a DP replica) | Restore at memory speed; no storage on the hot path | Correlated loss of both copies → fall back to storage | Flagship runs |
| Incremental / differential | Write only changed parts (embedding rows) | Much smaller checkpoints | Restore needs chains; only some models change sparsely | Recommendation models (Check-N-Run) |

**Choice:** two tiers. **Fast**: every ~4 min (the 3.5 min optimum rounded to whole steps: 36 steps
× 6.3 s), each rank copies its 297 MB to pinned host memory (the PCIe transfer itself is ~6 ms at
50 GB/s; budget ≈ 2 s of blocking for the step barrier, staging and bookkeeping, an assumption to
measure) and replicates it to a peer node in a different rack. **Persistent**: every
30 min, the agents upload from host RAM to object storage (4.9 TB at ~50 GB/s ≈ 100 s, in the
background), keys spread over prefixes by rank hash, multipart parts with checksums, manifest
written last with `If-None-Match` ([`blob_storage`](../blob_storage/) sections 10–11, `put_object`
and `complete_multipart_upload` in [`blob_storage/object_store.hpp`](../blob_storage/object_store.hpp)).
Retention: last 3 persistent, one every 6 hours for the run (288 × 4.9 TB = 1.4 PB), milestone
weights forever.

**A checkpoint is more than weights.** Include optimizer state, LR scheduler, step, the data
cursor, RNG states for every rank, loss-scaler state and the parallel layout (so a restore onto a
different DP size can reshard). **Test restore continuously**: once a day, restore the latest
persistent checkpoint on a few nodes and check that the loss of a fixed batch matches the live run;
a run that cannot resume is a run that will be lost.

**Storage is bursty.** 128 ranks per pod uploading at once are a synchronized load spike (Llama 3
calls bursty checkpoint writes a major challenge for its 2 TB/s sustained, 7 TB/s peak storage
fabric). Stagger uploads by DP replica and rate-limit per node; the fast tier means the upload has
30 minutes, not 30 seconds.

### 6.4 Failure detection, automatic restart, stragglers and bad GPUs

Failures in synchronous training come in four shapes, and only the first one is loud.

| Failure | Signal | Detection target |
|---|---|---|
| Crash (XID 79 "GPU fell off the bus", ECC double-bit, NIC down, OOM) | Process exit, XID in kernel log | Seconds |
| Hang (a rank stuck in a collective; a dead link) | No step progress; NCCL watchdog | 1–2 min, not the default 10–30 min collective timeout |
| Straggler (thermal throttling, a degraded NIC, a slow host) | One rank's compute or collective-wait time is an outlier | Minutes |
| Silent data corruption (a GPU computes wrong numbers) | Per-rank gradient-norm outlier; paired replicas disagree before the reduce; loss anomaly | Hours, by design |

**Detection.**

- **Progress watchdog:** the controller expects a step every ~6.3 s; no progress for
  max(60 s, 10 × p50 step time) is a hang. The flight recorder of the stuck collective names the
  ranks that never arrived; those nodes are suspects.
- **Per-rank timing:** each rank reports compute time and time spent waiting in collectives. In a
  synchronous step, the slow rank is the one with the **least** waiting and the most compute; the
  others wait for it (the per-rank analysis MegaScale describes).
- **Health signals:** DCGM diagnostics, XID/ECC counters, NVLink and InfiniBand error counters,
  link flaps, GPU temperature and clocks. A node with rising correctable errors is drained
  proactively at the next checkpoint.
- **SDC:** DP replicas of the same parameters should be **bit-identical** (ML repo section 7 shows
  replicas match to 0.0 because they apply identical updates), but a cross-replica checksum only
  catches corruption that happens **after** the reduction (a flipped bit in one replica's stored
  weights, a bad all-gather receive). A GPU that computes a wrong gradient is invisible to it:
  under ZeRO-1 its local gradient enters the reduce-scatter **sum**, every rank receives the same
  corrupted shard, each shard's single owner applies the update, and the all-gather hands every
  replica identical, identically wrong weights. Catch compute SDC **before the reduce**:
  - **Per-rank pre-reduction gradient norms:** each rank logs the norm $\lVert g_r \rVert$ of its local
    gradient every step (the length of the vector, √ of the sum of squares: one number; ranks see
    different micro-batches, so norms differ but
    cluster). A rank that is a repeated outlier (more than 6 standard deviations from the mean of the
    128 DP ranks of its shard) or
    emits NaN/Inf is a suspect, and the step can be skipped before the sum is applied.
  - **Redundant computation on two replicas:** each step, one pair of DP replicas is fed the same
    micro-batches with deterministic kernels and compares its local gradients rank by rank, bitwise, before
    the reduce-scatter; a mismatch names one of two nodes, and a third replica breaks the tie.
    After the compare, the shadow replica's gradient is **zeroed** (it contributes nothing to the
    reduce-scatter sum), so the step averages over 127 distinct replicas' micro-batches: the
    gradient divisor and the global batch size count 127 replicas, not 128, and the data loader
    assigns the shadow no new samples, so its micro-batches are neither double-counted nor skipped
    from the data cursor. Rotating the pair covers all 128 replicas every 64 steps (~7 min) for one replica's worth of
    duplicated work, ~1/128 ≈ 0.8% of the job's compute; sample 1 step in 10 for 0.08% and ~70 min coverage.
  - **Known-answer tests:** at each fast checkpoint, every GPU runs a fixed GEMM and a fixed
    forward/backward batch with a golden output (seconds); fleet studies of defective CPU cores
    found many corrupt reproducibly under specific instruction patterns (Meta's *Silent Data
    Corruptions at Scale*, 2021; Google's *Cores that don't count*, HotOS 2021), and GPU fleets are
    screened the same way, so this catches them between real steps.
  Loss and gradient-norm spikes of the whole job are the cheapest, noisiest signal; deterministic
  re-execution of a step on suspect nodes confirms before quarantine.

**Automatic restart is a state machine in the job controller:** abort all ranks of the current
epoch → cordon suspects → swap in hot spares (same pod, same rail group) → bump the epoch → relaunch
from the newest checkpoint present in RAM or storage. Budget: detection ≤ 1 min, teardown 15 s,
relaunch with pre-pulled images and pre-warmed environments 30 s, NCCL init and rendezvous on
16k ranks 30–60 s, restore from RAM 15 s: **~3 min**. A circuit breaker stops the loop: more than
6 restarts per hour, or the same failure on fresh nodes, means a software bug, and paging a human
beats burning 16k GPUs in a crash loop ([`reliability`](../reliability/) section 4).

**Hot spares.** The flagship sees ~7.8 interruptions per day; if a node's diagnosis-and-repair takes
a day on average, ~8 nodes are always in repair (Little's law: rate × time). Failures are random, so
that number swings by about √8 ≈ 3 in quiet times and jumps when a switch or a driver takes many nodes
at once. Keep **32 hot spare nodes** (256 GPUs, 1.6%) inside
the job's pods, running burn-in or preemptible work, so a replacement is a placement, not a
procurement. Without spares, the job must shrink (elastic DP) or wait.

**When to evict a straggler.** One GPU running 10% slow makes the whole job 10% slow: 1,638 GPUs'
worth of waste ≈ \$4,100/hour. Replacing the node costs one restart (~3 min of the job ≈ \$2,000) if
done right after a fast checkpoint. Break-even: restart time ÷ slowdown = 3 min ÷ 0.10 = **30 min**;
anything slower than ~2% that will last more than a few hours should be evicted at the next
checkpoint boundary.

**Pre-flight beats in-flight.** New and repaired nodes go through burn-in (stress, DCGM long
diagnostics, NCCL all-reduce bandwidth tests within the rack and pod) before they rejoin; every job
start runs a short collective bandwidth probe, because a single slow link in a ring caps every
step.

### 6.5 The data loading pipeline

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Each rank reads raw files from object storage and processes them | Random reads, on-the-fly tokenization or decode | No extra system | CPU-bound for images; nondeterministic order; small-object request storms | Prototypes |
| Pre-tokenized packed shards + deterministic index | Offline job tokenizes, packs into 8k sequences, writes large shards; the global order is a pure function of (seed, step) | Exact resume; trivial bandwidth for text; sequential reads | Re-shuffling needs a new index; offline pipeline to run | **Default for text** |
| Local NVMe staging | Prefetch upcoming shards to node NVMe | Hides storage latency and outages | Disk space; staging logic | Large datasets, flaky storage |
| Disaggregated preprocessing service (tf.data service, Meta DSI style) | A CPU fleet decodes, augments and batches; trainers pull ready tensors | Scales CPU independently; GPU never waits | Another service with its own failure modes | Images, video, recommendation |

**Choice for text:** pre-tokenized, packed shards (1–4 GB each) in object storage, an index that
maps (seed, global sample number) → (shard, offset), streaming reads with a few minutes of prefetch
to local NVMe. The loader's whole state is the global step, which goes into the checkpoint; a
restart, a resize (DP 128 → 120) or a preemption resumes the **exact** sample sequence, which keeps
experiments reproducible and avoids silently repeating or skipping data. At 10.7 MB/s for the whole
job, the storage cost of text loading is negligible.

**Choice for multimodal:** the same deterministic index, plus a disaggregated CPU preprocessing fleet
sized from measured decode rates (at ~1M images/s and an assumed ~300 decodes/s per core, ~3,300
cores), autoscaled on trainer input-queue depth. The SLI is **input stall time per step**: any
non-zero value is GPU time paid for nothing.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x fleet (370k GPUs) | One site cannot supply ~560 MW; MTBF of a 100k-GPU job ≈ 30 min | Multi-site training with hierarchical DP across sites (variant 2); checkpoint cost must fall to seconds (in-memory only), detection to seconds |
| NVL72-class racks | Placement unit and failure domain change to 72 GPUs | Rack-level blocks; spare GPUs inside each rack; TP/EP up to 72 |
| 10x more teams and small jobs | Fragmentation; fair share disputes; queue waits for 1-GPU jobs | Separate small-job pods with GPU sharing (MIG/time-slicing for notebooks), clear quota APIs, chargeback |
| Several GPU generations | Jobs tuned for one shape; heterogeneous MFU | Normalize quotas in "H100-equivalents"; place by job affinity; retire old generations into eval/inference |
| Power and cooling limits | Synchronized step pauses swing tens of MW (Llama 3 reports this) | Coordinate checkpoint/restart power ramps with the facility; avoid fleet-wide synchronous pauses |

**Multi-region.** Training does not need users nearby; regions exist because power and GPUs do.
Keep each job in one site unless forced; replicate checkpoints and datasets asynchronously to a
second site so that a site loss costs time, not the run. The control plane runs per site with a
global quota service (eventually consistent is fine: quotas change daily, not per second).

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| GPU/node crash (XID, ECC, PSU) | Process exit, XID, heartbeat loss | Abort epoch, swap hot spare, restore from RAM | ~3–5 min pause + ≤ 4 min recompute |
| Collective hang | Progress watchdog (60 s), flight recorder | Kill epoch; suspect nodes to diagnosis | Same as crash |
| Straggler | Per-rank compute vs wait outliers | Evict at next fast checkpoint if slowdown × remaining time > restart cost | 2–10% slower until evicted |
| Silent data corruption | Per-rank pre-reduction gradient-norm outlier, paired-replica gradient mismatch, known-answer test failure, loss spikes (DP-replica checksums catch only post-reduction corruption) | Quarantine node; roll back to a checkpoint before the anomaly | Lost hours if detected late |
| Loss spike / NaN (not hardware) | Loss and grad-norm monitors | Roll back ~100 steps, skip the offending data batches (PaLM's recipe) | Human decision, hours |
| Rack power or ToR switch failure | 2 nodes (16 GPUs) vanish together | Peer RAM copies in a different rack; fall back to persistent tier if needed | ≤ 4 min recompute from RAM, ≤ 30 min from the persistent tier |
| Object store slowdown | Upload latency, backlog in host RAM | Fast tier keeps working; stretch persistent interval; alert | None unless prolonged |
| Scheduler leader dies | Lease expiry in etcd | New leader with higher term; fenced allocations | New placements wait ~10 s |
| Control DB down | API errors | Running jobs unaffected; restarts use controller's cached allocation and spares | New jobs wait |
| Crash loop from a software bug | > 6 restarts/hour, same error on fresh nodes | Circuit breaker stops restarts and pages the owner | Job paused, GPUs reassigned to preemptible work |
| Bad image or driver rollout | Fleet-wide failure-rate jump after a change | Staged driver/firmware rollouts by pod; automatic rollback | Bounded to the canary pod |

---

## 9. Security, privacy and abuse

- **Weights and data are the crown jewels.** Checkpoints and milestone weights live in buckets with
  per-project encryption keys and no public egress; downloads of full weights need approval and are
  audited. Training nodes have no general internet access.
- **Tenant isolation:** large jobs get whole nodes (no co-tenancy on a node); GPU memory is scrubbed
  between jobs; InfiniBand partition keys or per-tenant VLANs/VRFs on RoCE keep tenants off each
  other's fabric; small shared nodes use MIG partitions for hardware isolation.
- **Data governance:** dataset manifests carry license, provenance and PII-scrubbing status; a job
  can only read datasets its project is approved for; lineage (dataset version → run → checkpoint →
  released model) is recorded for audits and takedown requests.
- **Supply chain:** signed images pinned by digest, signed drivers and firmware with staged
  rollouts; node agents attest their software before receiving credentials.
- **Abuse:** quota and priority labels are policy; a "production" label needs an owner approval,
  otherwise everyone becomes production.

---

## 10. Observability and SLOs

**Two numbers explain the money:**

```math
\text{MFU} = \frac{\text{model FLOPs per step}}{\text{step time} \times \text{GPUs} \times \text{peak FLOP/s}}, \qquad
\text{goodput} = \frac{\text{GPU-hours that produced kept progress}}{\text{GPU-hours allocated}}
```

MFU (PaLM's definition, ML repo section 15) counts only the model's FLOPs, not recomputation; at 6.3
s per step and 4.1 × 10¹⁹ FLOPs it is 4.1 × 10¹⁹ ÷ (6.3 × 16,384 × 989 × 10¹²) = 40%. Goodput
subtracts checkpoint blocking, recomputation after failures, restarts, hangs and input stalls.
Useful FLOPs per dollar = peak × MFU × goodput × fleet allocation: 40% × 95% × 90% ≈ 34% of the
FLOPs you pay for.

| SLI | SLO |
|---|---|
| Flagship runtime goodput (rolling 7 days) | ≥ 95% |
| Time from fault to first new step | p50 < 5 min, p99 < 15 min |
| Fast checkpoint age at failure | p99 < 5 min |
| Persistent checkpoint success | 100% of attempts commit or alert within 1 interval |
| Queue wait, small interactive jobs | p95 < 5 min |
| Guaranteed quota honoured | Within 10 min of request, 99% |
| Healthy GPUs allocated | ≥ 90% |

- **Dashboards:** per job: step time (p50 and max over ranks), MFU, goodput waterfall (allocated →
  minus checkpointing → minus recompute → minus restarts → minus input stalls), restarts with
  causes. Per fleet: interruptions per 1,000 GPU-days by cause (GPU, NIC, switch, software), nodes in
  repair, spares available, allocation by team and class, reservation idle time.
- **Per-rank telemetry at scale:** 36,864 GPUs × 20 series every 10 s = 74k samples/s, comfortably a
  TSDB workload ([`observability`](../observability/) sections 5–7); keep per-rank step-time
  histograms as mergeable sketches ([`observability/sketches.hpp`](../observability/sketches.hpp)).
- **Alerts:** burn-rate alerts on the goodput SLO ([`observability`](../observability/) section 12,
  [`observability/slo.hpp`](../observability/slo.hpp)), not on individual node failures, which are
  routine and handled automatically; page on a crash loop, a straggler that automation could not
  evict, or a checkpoint that failed to commit.

---

## 11. Cost

Assumed \$2.50 per H100-hour (a blended reserved price, the same assumption as
[`24-llm-serving-platform.md`](24-llm-serving-platform.md); real prices vary widely by contract),
object storage \$0.02 per GB-month, power \$0.08 per kWh.

| Item | Arithmetic | Monthly |
|---|---|---|
| GPU fleet (rented) | 36,864 × \$2.50 × 730 h | ≈ \$67M |
| Flagship run, whole | 28.4M GPU-hours × \$2.50 | ≈ \$71M per run |
| Checkpoint retention | 1.4 PB × \$0.02/GB | ≈ \$28k |
| Datasets (assumed 30 PB incl. multimodal) | 30 × 10⁶ GB × \$0.02 | ≈ \$600k |
| Control plane, health, telemetry | ~100 CPU nodes | < \$0.2M |
| *If owned:* power | 56 MW × 730 h × \$80/MWh | ≈ \$3.3M |

Storage and control plane are rounding errors; **the bill is GPU-hours, and the levers are the
fraction that becomes model progress**:

1. **Goodput.** 79% → 96% on the flagship is ~\$14M per run (6.3). Each point is ~\$0.7M.
2. **MFU.** 40% → 44% is 10% more speed but a 9% shorter run (time is 1 ÷ speed: 40 ÷ 44 = 0.91),
   ~\$6.5M: overlap communication, topology-aligned
   placement (6.1), fewer pipeline bubbles, kernel work.
3. **Allocation.** Idle GPUs from reservations and fragmentation (5% ≈ \$3.4M/month): fill with
   preemptible work, which needs cheap checkpoints.
4. **Stragglers.** A 10% straggler left for a day on the flagship costs ~\$98k.
5. **Owning vs renting.** An 8-GPU H100 server costs on the order of \$250–300k; with network,
   storage and facility (~30% more) and 4-year depreciation, 4,608 nodes × \$275k × 1.3 ÷ 48 months ≈
   \$34M/month
   plus \$3.3M power: ~40% below the rented price at high utilization, but you carry the risk of a
   generation change and of utilization falling.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Queue + workers that launch containers on GPUs | Gang scheduling, quotas, automatic restart, checkpoints | Goodput-weighted GPU-hours as the product; flagship vs long tail as separate problems with separate SLOs |
| Data & storage | Save checkpoints to S3 | Sharded async checkpoints, atomic manifest, deterministic data order | Checkpoint tiers sized by Young/Daly; restore tested daily; data lineage for audits |
| Scaling | Add GPUs | Topology-aware packing, block placement, hierarchical all-reduce | Placement as a function of link bandwidth per traffic class; MTBF ∝ 1/N forces in-memory recovery; power as a constraint |
| Failure handling | Retry the job | Health checks, hot spares, hang watchdog, cordon and repair | SDC detection before the reduce (per-rank gradient norms, paired redundant computation, known-answer tests), knowing why DP-replica checksums miss compute errors; straggler eviction economics; crash-loop circuit breakers |
| Cost / operability | GPUs are expensive | MFU dashboards, utilization by team | Goodput waterfall in dollars; rent vs own; preemptible filler as a utilization lever |
| Evolution | Upgrade GPUs | Support new hardware shapes | NVL72-class domains, multi-site training, multi-generation fleets normalized in quotas |

**Principal-only insights**

- **The restart path is the product.** After checkpoints become asynchronous, detection and restart
  time dominate the waste (6.3). Teams that optimize storage bandwidth while restarts take 20 minutes
  are optimizing the wrong term.
- **Failure rate is a design input that grows with N.** A job's MTBF falls as 1/N and the optimal
  waste grows as $\sqrt{2C/M}$; doubling the job size with the same checkpoint cost raises
  checkpoint waste by √2. Scaling to 100k GPUs is a reliability project before it is a networking
  project.
- **The scheduler is a topology compiler.** The job spec should describe traffic classes (TP, PP,
  DP) and the scheduler maps them to links; a scheduler that sees "N GPUs" leaves 9x of TP bandwidth
  on the table.
- **Preemption is only a policy if checkpoints are cheap.** Borrowing, backfill and filler work all
  depend on a 2-second checkpoint; invest there first and utilization follows.
- **Do not build** a new collective library, a new distributed file system or a new container
  orchestrator first. Build what is specific to you: placement policy, the restart state machine,
  health/repair automation, goodput accounting.
- **Org design:** separate the platform team (scheduler, health, checkpoints) from the run team
  (model, data, recipes); the interface is the job spec and the goodput SLO. Without that line,
  every flagship incident becomes a blame argument between "bad GPUs" and "bad code".

---

## 13. Common mistakes and red flags

- Scheduling ranks one at a time (no gang) or ignoring topology ("16,384 GPUs anywhere").
- Putting tensor parallelism across nodes, or any TP/PP group across the 1:7 pod boundary.
- A fixed hourly checkpoint without computing it from MTBF and checkpoint cost; synchronous
  checkpoints that stall 16k GPUs for a minute.
- Relying on the default collective timeout (tens of minutes) to detect hangs.
- No hot spares: every failure waits for a repair or shrinks the job.
- Treating the data loader as stateless (non-reproducible restarts, repeated or skipped data).
- Measuring utilization as "GPUs allocated" instead of MFU × goodput.
- Ignoring silent data corruption, or treating a 10% straggler as noise.

---

## 14. Follow-up questions

1. **How do you choose the checkpoint interval, and what happens when the job doubles in size?**

   <details><summary>Answer</summary>

   Use Young/Daly: $\tau \approx \sqrt{2MC}$. With $M$ = 3.1 h and a 2 s blocking checkpoint,
   $\tau \approx 3.5$ min and checkpoint-related waste ≈ 1.9%. Doubling the GPUs halves $M$ to 1.55 h,
   so $\tau$ shrinks by √2 to ~2.5 min and the waste grows by √2 to ~2.7%, while restart overhead
   $(R + D)/M$ doubles. The fix is to keep $C$ and $R$ falling as N grows: in-memory checkpoints,
   faster detection, pre-warmed spares.

   </details>

2. **The flagship's step time rose from 6.3 s to 6.9 s overnight. How do you find the cause?**

   <details><summary>Answer</summary>

   Compare per-rank compute and collective-wait times: if one rank has the most compute and the least
   waiting, it is a straggler (throttling GPU: check clocks and temperature). If everyone waits more in
   one collective, suspect a link: per-rail NIC counters, a flapping switch port, or an all-reduce
   bandwidth probe on suspects. If all ranks are slower in compute, look for a software or data change
   (longer sequences, a kernel regression). Evict a straggler at the next fast checkpoint: a 10%
   slowdown costs ~\$4,100/hour, a restart ~\$2,000.

   </details>

3. **How do you preempt a 4,096-GPU research job for a production job without losing its work?**

   <details><summary>Answer</summary>

   Send `SIGTERM` with a 120 s grace period; the job finishes its step, takes a fast checkpoint to host
   RAM (~2 s) and exits while agents finish the upload. The victim is chosen so that its release yields
   the needed topology (whole blocks in the right pods) and so that it has the least work since its last
   checkpoint. It re-queues at its priority and resumes from that checkpoint, possibly at a different
   DP size if it is elastic.

   </details>

4. **Why can't you just use the default Kubernetes scheduler?**

   <details><summary>Answer</summary>

   It places pods one by one: two 1,024-GPU jobs can each get half their pods and wait forever, holding
   1,024 idle GPUs (a deadlock). It also knows nothing about NVLink domains, rails or pods. Use gang
   scheduling (Kueue, Volcano, coscheduling plugins, or Slurm) plus topology-aware placement, and keep
   Kubernetes for what it is good at: running containers and node lifecycle.

   </details>

5. **How do you detect silent data corruption?**

   <details><summary>Answer</summary>

   A cross-replica checksum of the parameters is not enough: under ZeRO-1 a GPU that computes a
   wrong gradient feeds it into the reduce-scatter sum, so every replica receives and applies the
   same corrupted update and the replicas stay bit-identical; the checksum only catches
   corruption after the reduction (one replica's stored weights). Detect before the reduce:
   per-rank pre-reduction gradient norms (an outlier rank among the 128 is a suspect), redundant
   computation of one micro-batch on a rotating pair of replicas compared bitwise (~0.8% of
   compute for full coverage every ~7 min), and known-answer GEMM tests at checkpoints. Confirm by
   deterministic re-execution on the suspect node, and roll back to a checkpoint from before the
   first anomaly, because a corrupted gradient is already in every replica's weights.

   </details>

6. **A collective hangs: all GPUs at 100%, no progress. What does the platform do?**

   <details><summary>Answer</summary>

   The progress watchdog fires after ~60 s without a step (not the default collective timeout of tens
   of minutes). The controller dumps the collective flight recorder and stacks of every rank, identifies
   ranks that never entered the collective or nodes with link errors, cordons them, and restarts from the
   fast checkpoint on hot spares. If the same hang recurs on fresh nodes, it is a software bug (a rank
   on a different code path), so the circuit breaker stops and pages.

   </details>

7. **How do you guarantee the data order is identical after a restart or a resize?**

   <details><summary>Answer</summary>

   Make the global sample order a pure function of (seed, global sample index) over a fixed,
   versioned dataset index, and store only the global step in the checkpoint. Each DP rank derives its
   slice from the step and its rank; resizing from 128 to 120 replicas changes the slicing of the same
   global batch sequence, not the sequence itself. Never rely on iterator state inside worker processes.

   </details>

8. **How many hot spares do you keep, and where?**

   <details><summary>Answer</summary>

   Spares ≈ failure rate × repair time + headroom for straggler evictions: 7.8 interruptions per day ×
   ~1 day per repair ≈ 8 nodes; keep 32 (1.6%) so a burst does not exhaust them. Place them inside the
   job's pods and rail groups so a replacement preserves topology. Run burn-in or preemptible work on
   them so they are warm and verified rather than idle.

   </details>

9. **How would you train across two data centers?**

   <details><summary>Answer</summary>

   Keep TP and PP inside each site and split only DP across sites. Order every DP ring by site, so
   it crosses the WAN on only 2 edges (~1.6 TB per direction per step here), or better, use a
   hierarchical all-reduce: reduce inside each site, exchange one site-level shard across the WAN
   (~810 GB per direction, about half the ring's), broadcast back. Either must fit the inter-site
   bandwidth within the backward pass; if it does not, sync less often (local-SGD/DiLoCo-style outer
   steps) or compress. Checkpoints replicate across sites so a site loss costs time, not the run.

   </details>

10. **When is it worth making jobs elastic?**

    <details><summary>Answer</summary>

    When the job would otherwise wait for capacity: no spares after a burst of failures, preemptible or
    spot capacity, or shared clusters where the scheduler wants to shrink a job instead of preempting it.
    The price is resharding on restore, a changed per-replica batch (keep the global batch constant via
    gradient accumulation) and framework complexity. Flagship runs usually prefer a fixed shape plus hot
    spares; research and fine-tuning fleets benefit most from elasticity.

    </details>

### Variants to practice

1. **The fleet moves to GB200 NVL72 racks: 72 GPUs share one NVLink domain, and the model is a mixture-of-experts that wants expert parallelism across 64 GPUs.**

   <details><summary>What changes</summary>

   The placement unit flips from the 8-GPU node to the 72-GPU rack: TP and expert-parallel all-to-all
   can now run at 900 GB/s each way per GPU instead of the 50 GB/s NIC, 18x more, so a 64-way EP group fits in
   one rack and only DP and PP leave it. The new bottleneck is the failure domain: one bad GPU breaks a
   64-GPU NVLink group, so the scheduler places 64-GPU groups on 72-GPU racks and keeps the other 8 as
   in-rack spares, trading ~11% of capacity for restarts that do not change topology. Health and
   repair now work at rack granularity (NVLink switch trays, liquid cooling), and the hot-spare math of
   6.4 is redone per rack rather than per node ([`networking`](../networking/),
   [`reliability`](../reliability/) section 14 on cells and blast radius).

   </details>

2. **Power limits force the next run to span two sites 80 km apart, connected by 50 Tb/s of fiber.**

   <details><summary>What changes</summary>

   The decision that flips is the DP all-reduce's topology. A topology-blind ring that interleaves
   the sites would cross the WAN on almost every edge. A **topology-aware** ring (the 128 replicas
   ordered by site) crosses it on only **2 of its 128 edges**, each carrying 2 × 127/128 × 6.3 ≈
   12.5 GB per step; with 128 such rings (one per TP × PP position) that is 128 × 12.5 GB ≈ 1.6 TB
   per direction per step, 0.26 s at 50 Tb/s, and each WAN edge gets 50 Tb/s ÷ 128 ≈ 49 GB/s, the
   same as an in-site NIC, so the ring is not slowed. A hierarchical all-reduce (reduce inside each
   site, exchange site-level shards, broadcast back) sends about the model's gradient once,
   405B × 2 B = 810 GB per direction, 0.13 s: **~2x less** WAN traffic than the topology-aware
   ring, not 128x, and its cross-site phase is a few large transfers instead of 254 ring steps that
   each wait ~0.4 ms of one-way WAN latency (~0.1 s per step).
   Both fit inside a 6.3 s step if overlapped; what you must forbid is the topology-blind order.
   Round-trip time adds ~1 ms per 100 km, harmless for bandwidth-bound collectives but fatal for TP or
   PP, which therefore never cross sites. If the inter-site link degrades, the job falls back to less
   frequent outer synchronization (local-SGD style) instead of stalling. Checkpoints replicate across
   sites, and the failure model gains a correlated "half the job vanished" case
   ([`estimation`](../estimation/) on bandwidth math, [`networking`](../networking/)).

   </details>

3. **Half the capacity is cloud spot instances at 60% off, with a 2-minute eviction notice and a mean time to eviction of 6 hours per node.**

   <details><summary>What changes</summary>

   The MTBF now comes from the market, not the hardware: a 512-node job loses a node every 6 h ÷ 512 ≈
   42 s on average, so a fixed-shape gang can never make progress. The decision that flips is
   elasticity: the job runs as many DP replicas as it currently holds, uses the 2-minute notice to finish
   the step and take a fast checkpoint (2 s), and reshards on every membership change; the global batch
   stays fixed via gradient accumulation. Young/Daly still sets the persistent interval, but with
   evictions announced in advance most "failures" cost no recomputation, and the dominant waste becomes
   re-rendezvous time per membership change, so membership changes are batched (e.g. every 5 min).
   Checkpoints must leave the spot nodes quickly: upload to object storage with multipart, not to local
   disks that vanish ([`blob_storage`](../blob_storage/) section 10, [`reliability`](../reliability/)).

   </details>

4. **The platform must also train recommendation models with 10 TB embedding tables on billions of user events per day.**

   <details><summary>What changes</summary>

   The checkpoint is dominated by embeddings (10 TB plus optimizer state), but only a small fraction of
   rows change between checkpoints, so incremental checkpoints of touched rows (Check-N-Run's approach)
   cut writes by an order of magnitude; restores replay a base plus deltas. The data loader flips from
   trivial to the bottleneck: feature reading, joining and transformation for billions of events can need
   more CPU and power than the trainers (Meta's DSI paper), so preprocessing becomes a disaggregated
   service sized on input stall time. Placement changes too: embedding shards are memory- and
   all-to-all-bound rather than FLOP-bound, so MFU is the wrong headline metric and samples per second
   at fixed model quality replaces it ([`blob_storage`](../blob_storage/),
   [`observability`](../observability/)).

   </details>

---

## 15. Real-world references

- **Meta, Llama 3:** Grattafiori et al., *The Llama 3 Herd of Models*, 2024: 16,384 H100s,
  [TP, CP, PP, DP] layout with 38–43% BF16 MFU; 24k-GPU RoCE and InfiniBand clusters at 400 Gb/s per
  GPU, pods of 3,072 GPUs with 1:7 oversubscription between pods; Tectonic storage (240 PB, 2 TB/s
  sustained, 7 TB/s peak), checkpoints of 1 MB to 4 GB per GPU; 466 interruptions in 54 days (419
  unexpected, ~78% hardware) with > 90% effective training time; power swings of tens of megawatts.
  Also Meta Engineering, *Building Meta's GenAI Infrastructure*, 2024, and Gangidi et al., *RDMA over
  Ethernet for Distributed AI Training at Meta Scale*, SIGCOMM 2024.
- **Google, Gemini:** *Gemini: A Family of Highly Capable Multimodal Models*, 2023: redundant in-memory
  copies of model state for fast recovery raised goodput of the largest job from 85% to 97%; silent
  data corruption as a scale problem. Jouppi et al., *TPU v4: An Optically Reconfigurable Supercomputer
  for Machine Learning*, ISCA 2023 (optical circuit switches route around failed hosts).
- **ByteDance, MegaScale:** Jiang et al., *MegaScale: Scaling Large Language Model Training to More Than
  10,000 GPUs*, NSDI 2024: 55.2% MFU on 12,288 GPUs for a 175B model; per-rank diagnostics and
  automatic fault localization and recovery (over 100 recoveries in one run).
- **Checkpoint math:** J. W. Young, *A First Order Approximation to the Optimum Checkpoint Interval*,
  CACM 1974; J. T. Daly, *A Higher Order Estimate of the Optimum Checkpoint Interval for Restart Dumps*,
  Future Generation Computer Systems, 2006.
- **Checkpointing systems:** Mohan et al., *CheckFreq*, FAST 2021; Eisenman et al., *Check-N-Run*,
  NSDI 2022 (incremental checkpoints for recommendation models); Wang et al., *GEMINI: Fast Failure
  Recovery in Distributed Training with In-Memory Checkpoints*, SOSP 2023; PyTorch Distributed
  Checkpoint (sharded, asynchronous save).
- **GPU cluster scheduling:** Jeon et al., *Analysis of Large-Scale Multi-Tenant GPU Clusters for DNN
  Training Workloads* (Microsoft Philly), USENIX ATC 2019; Xiao et al., *Gandiva*, OSDI 2018; Gu et al.,
  *Tiresias*, NSDI 2019; Narayanan et al., *Gavel*, OSDI 2020; Qiao et al., *Pollux*, OSDI 2021; Weng
  et al., *MLaaS in the Wild* (Alibaba), NSDI 2022; Slurm backfill and topology plugins; Kubernetes
  Kueue and Volcano for gang scheduling.
- **Parallelism and MFU:** Shoeybi et al., *Megatron-LM*, 2019, and Narayanan et al., *Efficient
  Large-Scale Language Model Training on GPU Clusters Using Megatron-LM*, SC 2021; Rajbhandari et al.,
  *ZeRO*, SC 2020; Chowdhery et al., *PaLM*, 2022 (the MFU definition).
- **Data loading:** Zhao et al., *Understanding Data Storage and Ingestion for Large-Scale Deep
  Recommendation Model Training* (Meta DSI), ISCA 2022; Audibert et al., *tf.data service: A Case for
  Disaggregating ML Input Data Processing*, SoCC 2023.
- **Companion code:** the ML repo's [distributed module](https://github.com/aman1117/ml/tree/main/distributed):
  memory math ([`memory.hpp`](https://github.com/aman1117/ml/blob/main/distributed/memory.hpp)), the
  ring all-reduce simulation ([`collectives.hpp`](https://github.com/aman1117/ml/blob/main/distributed/collectives.hpp),
  [`allreduce_visual`](https://github.com/aman1117/ml/blob/main/distributed/allreduce_visual.cpp)), ZeRO, tensor and pipeline parallelism, MFU measurement, each with checks.

Related designs: [`24-llm-serving-platform.md`](24-llm-serving-platform.md) (where the trained model
goes), [`19-job-scheduler.md`](19-job-scheduler.md) (leases, fencing and fairness for ordinary jobs),
[`28-ci-cd-platform.md`](28-ci-cd-platform.md) (a fleet of ephemeral workers with quotas).
