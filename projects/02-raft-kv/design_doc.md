# Design doc (one page): Raft-replicated key-value store

> **Author:** \<name> · **Date:** YYYY-MM-DD · **Status:** draft / reviewed / built
> **Long form:** when the system crosses teams or needs a real review, expand this into
> [`../../principal/templates/design_doc.md`](../../principal/templates/design_doc.md) and record
> each big decision as an ADR ([`../../principal/templates/adr.md`](../../principal/templates/adr.md)).

Write this **before** the code, and keep it to one page. Every number should be either an
estimate with its arithmetic or a measurement with its source. Review it against
[`../../principal/templates/design_review_checklist.md`](../../principal/templates/design_review_checklist.md).

## 1. Context

What exists today (or what problem this project models) and why it needs a distributed system.
Two or three sentences.

## 2. Goals and non-goals

| Goals (measurable) | Non-goals (and why) |
|--------------------|---------------------|
| e.g. linearizable GET/PUT with one node down | e.g. multi-key transactions: not needed for this workload |
| | |

## 3. Requirements and SLOs

- **Functional:** the operations and their semantics.
- **Correctness property** (what the checker tests): e.g. "every history is linearizable",
  "no acknowledged write is ever lost", "each input event is counted exactly once".
- **SLOs:** latency (p50/p99 at a stated load), availability (and what counts as down),
  durability, freshness or staleness bound, recovery time.

## 4. Estimates

Show the arithmetic ([`../../estimation/`](../../estimation/)): request rate (average, peak) →
bytes per item → storage → bandwidth → per-node capacity (measured service time, utilization
target) → number of nodes, with headroom for one node down.

## 5. API

Operations or endpoints with request/response, idempotency (keys, client sessions), errors and
which are retryable, timeouts, pagination if any.

## 6. Data model

Keys and values, the on-disk format, the partition key, indexes, the size of one record.

## 7. Design

A diagram and the two critical flows (the happy path and one failure path) as sequence
diagrams. For each component: what it does, which module code it comes from, and what changes
when it runs as a real process.

## 8. Alternatives considered

| Option | How it works | Pros | Cons | Why not (or why) |
|--------|--------------|------|------|------------------|
| | | | | |

## 9. Failure modes

| Failure | Detection | Mitigation | User impact | Nemesis test |
|---------|-----------|------------|-------------|--------------|
| Node crash (`kill -9`) | | | | |
| Network partition | | | | |
| Slow node / slow disk | | | | |
| Disk full / `fsync` error | | | | |
| Clock skew | | | | |
| Overload (2x–3x target) | | | | |

## 10. Rollout and migration

How you would deploy and upgrade it without downtime (rolling restart, mixed versions,
on-disk format changes), how you would migrate data into it, and how you roll back.

## 11. Cost

The dominant cost at production scale (machines, storage, cross-zone traffic), with the
arithmetic ([`../../principal/cost_model.hpp`](../../principal/cost_model.hpp)), and the main
lever to reduce it.

## 12. Open questions

What you don't know yet, how you will find out (a measurement, a prototype, a paper), and the
decision each answer drives.
