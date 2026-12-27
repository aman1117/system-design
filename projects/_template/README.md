# Project NN: <name>

One sentence: what the system does, for whom, and the promise it keeps (e.g. "a 3-node
replicated KV store that never loses an acknowledged write and serves linearizable reads").

**Dates:** start YYYY-MM-DD, ship by YYYY-MM-DD (4–6 weeks).
**Modules used:** e.g. [`../../consensus/`](../../consensus/), [`../../storage_engines/`](../../storage_engines/).
**Spec:** [`design_doc.md`](design_doc.md) (written before the code) · **Failures:** [`failure_log.md`](failure_log.md)

---

## 0. How to run

Everything from the repo root, in C++20 with only the standard library and `common/`. Output (logs,
histories, reports) goes to `projects/NN-name/out/`.

| Command | What it does | Time |
|---------|--------------|------|
| `python projects/NN-name/run.py --check-only` | The copied module checks + the project's unit checks | < 30 s |
| `python projects/NN-name/run.py --nodes 3 --seed 1` | Start the cluster on `127.0.0.1` (random ports), run a smoke workload, stop | < 1 min |
| `python projects/NN-name/run.py --load 2000 --duration 600 --seed 1` | Open-loop load test at the target rate; writes the latency report | 10 min |
| `python projects/NN-name/run.py --nemesis partitions,kills --runs 100 --seed 1` | Seeded fault-injection runs, each judged by the checker | |
| `python projects/NN-name/run.py --negative-control` | The same runs with one mechanism disabled: the checker must fail | |

Reproduce any failure with the seed and schedule from its `failure_log.md` entry.

## 1. Problem

- The user and the job the system does for them:
- The promise (the correctness property the checker tests), stated precisely:
- Why a simpler system (one process, one database, a managed service) is not enough, or what
  this project teaches that the simpler one would hide:
- Out of scope:

## 2. SLOs

Set before coding (copied from the design doc), measured after.

| SLI | SLO | Measured | Met? |
|-----|-----|----------|------|
| Request latency (p99) at target load | e.g. ≤ 10 ms at 5,000 req/s | | |
| Availability (successful requests / valid requests) | e.g. ≥ 99.9% with one node down | | |
| Durability | e.g. 0 acknowledged writes lost in ≥ 100 nemesis runs | | |
| Correctness | e.g. 0 linearizability violations in ≥ 100 nemesis runs | | |
| Recovery time after leader / node loss | e.g. ≤ 2 s to first successful write | | |

## 3. Design summary

One diagram (Mermaid) and one paragraph; the full reasoning lives in
[`design_doc.md`](design_doc.md).

| Component | File | Copied from (module) | What changed for real processes |
|-----------|------|----------------------|---------------------------------|
| | | | |

## 4. Results (with numbers)

### Load test

Open-loop, seeded, after a warm-up. Hardware and OS:

| Offered load (req/s) | Throughput | p50 | p99 | p999 | Error rate | CPU per node |
|----------------------|------------|-----|-----|------|------------|--------------|
| | | | | | | |

- The knee (load at which p99 crosses the SLO) and what bounds it (CPU, `fsync`, the network,
  a lock, one busy thread), with the evidence:
- Prediction vs measurement (e.g. `../../estimation/queue_sim.py` with your measured service
  time):

### Fault injection and checker

| Fault (nemesis) | Runs | Checker verdict | Recovery time (p50 / max) | Notes |
|-----------------|------|-----------------|---------------------------|-------|
| `kill -9` of the leader / a random node | | | | |
| Partition (majority / minority) | | | | |
| Delay and loss on one link | | | | |
| Disk full / `fsync` failure | | | | |
| Clock skew | | | | |
| **Negative control** (mechanism disabled) | | must FAIL | | |

## 5. Failures found

The top three from [`failure_log.md`](failure_log.md): symptom, root cause, fix, and the
regression run that now guards it.

1.
2.
3.

## 6. Write-up

- Final numbers (one paragraph a stranger can quote):
- Trade-offs made (consistency vs latency vs availability vs cost) and why:
- What the module's simulation got right, and what only real processes revealed:
- What surprised me:
- What I would do next with 2x the time, and what breaks first at 100x the load:
