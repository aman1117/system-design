# Design review checklist

Use it as a reviewer (ask the questions) or as an author (answer them in the doc before the
review). Every "no" or "unknown" is not a veto; it is a risk to write down with an owner.
Mark each item ✅ (addressed), ⚠️ (risk accepted, see risk register) or ❌ (must fix).

## 1. Problem and scope
- [ ] The problem is stated with numbers (latency, error rate, cost, toil), not adjectives.
- [ ] Goals are measurable; non-goals are explicit.
- [ ] "Do nothing" and "buy" were considered as alternatives.

## 2. Correctness
- [ ] The consistency model is stated per read path (strong, read-your-writes, eventual + bound).
- [ ] Every write path is idempotent or has a dedup key; retries cannot double-apply.
- [ ] Concurrency: what happens when two writers race? (locks, versions, fencing tokens)
- [ ] Ordering assumptions are explicit (per key? global? none?).
- [ ] Clocks: nothing depends on wall-clock agreement across machines without a bound.

## 3. Scalability and performance
- [ ] Back-of-the-envelope estimates for today, 3x and 10x, with the arithmetic shown.
- [ ] The partition key is chosen from access patterns; hot keys/hot partitions are addressed.
- [ ] Fan-out (per request and per write) is bounded; tail latency under fan-out is considered.
- [ ] The first component to saturate at 10x is named, with its fix.

## 4. Reliability
- [ ] Failure-mode table: failure → detection → mitigation → user impact.
- [ ] Every remote call has a timeout, a retry budget with backoff + jitter, and a fallback.
- [ ] Overload behaviour: backpressure, load shedding, priority; no unbounded queues.
- [ ] Blast radius: cells/shards/regions; a bad deploy or bad config reaches a fraction first.
- [ ] Dependencies' SLOs are known; our SLO is achievable given them (availabilities multiply).
- [ ] Capacity: headroom target, N+2 or zone-loss survival, and the planning cadence.

## 5. Security and privacy
- [ ] Authn/z on every entry point; least privilege for service identities.
- [ ] Data classified; PII minimized, encrypted at rest and in transit; retention and deletion.
- [ ] Abuse cases (spam, scraping, enumeration, resource exhaustion) and rate limits.
- [ ] Secrets management and audit logging.

## 6. Operability and observability
- [ ] SLIs and SLOs defined; alerts on burn rate, not on causes.
- [ ] Dashboards for the golden signals; traces across the critical path.
- [ ] Deploy and rollback are automated; feature flags for risky behaviour; config is validated.
- [ ] Runbooks for the top failure modes; on-call ownership is clear.
- [ ] Safety rails on dangerous operations (capacity removal, data deletion, migrations).

## 7. Cost
- [ ] Monthly cost at launch and at 3x, by line item (compute, storage, egress, requests, cross-AZ).
- [ ] The dominant cost and its lever are identified; commitments vs on-demand considered.
- [ ] Cost per unit of business value (per request, per user, per GB) is tracked.

## 8. Evolvability and migration
- [ ] Rollout plan with phases, entry/exit criteria and a rollback for each phase.
- [ ] Schema/API changes are backward compatible (expand → migrate → contract).
- [ ] One-way doors are called out and justified; two-way doors are decided quickly.
- [ ] What would make us revisit this design is written down.

## 9. Organization
- [ ] Ownership: one team owns each component and its on-call.
- [ ] Team boundaries match service boundaries (Conway's law), or the mismatch is deliberate.
- [ ] The teams who must change something have reviewed and agreed (or disagreed and committed).
- [ ] The plan fits the people actually available, not the org chart we wish we had.
