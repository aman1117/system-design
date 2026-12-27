# Design doc: \<system or change name>

> **Author(s):** \<name> · **Reviewers:** \<names, one per affected team> · **Status:** draft / in review / approved / superseded
> **Last updated:** \<date> · **Decision needed by:** \<date> · **Related ADRs:** \<links>

A design doc is a tool for *thinking* and for *getting the decision right before the code
exists*. Keep it as short as the decision allows: 1–3 pages for a mini doc, up to ~10 for a
cross-team system. Delete every section that does not help a reviewer decide.

## 1. Context and problem

- What exists today (one paragraph and one diagram), and what is wrong with it **in numbers**
  (e.g. "p99 checkout latency is 1.8 s against a 500 ms SLO; 40% of it is the inventory call").
- Who is affected (users, teams, on-call) and what happens if we do nothing for a year.

## 2. Goals and non-goals

| Goals (measurable) | Non-goals (explicitly out of scope, and why) |
|---|---|
| <e.g. p99 < 300 ms at 3x today's peak> | \<e.g. multi-region writes: no customer need in the next 18 months> |
| \<e.g. zero lost orders across a zone failure> | \<e.g. replacing the billing system> |

## 3. Requirements and constraints

- **Functional:** the 3–6 behaviours that must work.
- **Non-functional:** latency SLO (p50/p99), availability (nines and what counts as down),
  durability, consistency (which reads must see which writes), throughput now and in 3 years.
- **Constraints:** deadlines, budget, compliance (PII, residency), team size and skills,
  systems we must integrate with.

## 4. Estimates

Show the arithmetic: DAU → QPS (avg, peak) → storage per year → bandwidth → machines → \$/month.
State which decision each number drives.

## 5. Proposed design

- System-context diagram, then the component diagram.
- The two or three critical flows as sequence diagrams (happy path *and* one failure path).
- APIs (request/response, idempotency, pagination, errors), data model (keys, partitioning,
  indexes), consistency model, caching, async work.
- **Degree of constraint:** what implementers may change freely vs what reviewers must re-approve.

## 6. Alternatives considered

| Option | How it works | Pros | Cons | Why not chosen (or: when we would choose it) |
|---|---|---|---|---|
| A (proposed) | | | | |
| B | | | | |
| Do nothing / buy | | | | |

For the decisive trade-off, write one sentence: *"X gives us A at the cost of B; we accept that
because C; we will revisit if D."*

## 7. Cross-cutting concerns

- **Reliability:** failure modes table (failure → detection → mitigation → user impact), blast
  radius, degradation modes, retries/timeouts/backpressure, dependency SLOs.
- **Security and privacy:** authn/z, data classification, encryption, abuse cases, audit.
- **Observability:** SLIs, SLOs, dashboards, alerts (with burn rates), runbooks.
- **Cost:** monthly \$ at launch and at 3x, dominant line item, the lever that reduces it.
- **Operability:** deploy, rollback, config, on-call load, capacity planning.

## 8. Rollout, migration and rollback

Phases with entry/exit criteria (shadow → dark launch → % rollout → cleanup), data migration
(backfill, dual-write or CDC, verification), the rollback plan for each phase, and the point of
no return (if any) called out explicitly.

## 9. Risks and open questions

| Risk | Likelihood (1–5) | Impact (1–5) | Mitigation / owner | Trigger to revisit |
|---|---|---|---|---|
| | | | | |

Open questions, each with an owner and a date.

## 10. Milestones and ownership

Who builds, who operates, who decides; milestones with dates; what "done" means.
