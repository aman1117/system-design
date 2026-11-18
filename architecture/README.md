# Architecture: services, events, sagas, cells and migrations, built and measured

Here the building blocks of the earlier modules become systems. You build from scratch the
patterns that decide how a system is cut into pieces and how the pieces stay correct together: an
event store with optimistic concurrency, projections, snapshots, upcasting and crypto-shredding; an
orchestrated saga that survives lost messages and its own crashes; an online migration that shows why
dual writes lose data and change data capture (CDC) doesn't; a cell router with blast-radius math and
shuffle sharding; the availability, latency and dollar cost of a service boundary; and the arithmetic
of multi-region writes. No Temporal, no Kafka, no Kubernetes: you see every line, and
`architecture_check.py` checks every claim.

> **Prerequisite:** idempotency keys ([`../api_design/`](../api_design/)), the outbox
> ([`../messaging/`](../messaging/)), replication lag, LWW and CRDTs
> ([`../replication/`](../replication/)), 2PC ([`../consensus/`](../consensus/)), timeouts and retries
> ([`../reliability/`](../reliability/)), availability and tail math ([`../estimation/`](../estimation/)).
>
> **Used by:** [`../interviews/17-payment-system.md`](../interviews/17-payment-system.md),
> [`../interviews/28-ci-cd-platform.md`](../interviews/28-ci-cd-platform.md),
> [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md),
> [`../interviews/26-hotel-reservation.md`](../interviews/26-hotel-reservation.md),
> [`../interviews/19-job-scheduler.md`](../interviews/19-job-scheduler.md),
> [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md), and the
> strategy in [`../principal/`](../principal/).

## Files

| File | What it teaches |
|------|-----------------|
| `event_sourcing.py` | `EventStore` (streams, global positions, `append(..., expected_version)` as compare-and-set); the `BankAccount` aggregate; `Repository` (snapshot + tail replay, counts `events_applied`); `execute` (load, decide, append, retry on conflict); `BalanceProjection` / `OwnerDirectory` read models with checkpoints; `upcast`; `KeyVault` crypto-shredding; `concurrent_withdrawals`; `replay_cost`. |
| `saga.py` | Trip-booking saga: services with idempotency tables, holds and tombstones; a `Network` that loses requests or responses; `CrashInjector`; `SagaLog`; `Orchestrator` (compensatable steps, pivot, retriable steps, `rebuild` + `resume`); `check_invariants`; `simulate` with negative controls. |
| `migration.py` | Online migration while the app writes: `run_naive` (dual write + blind backfill) vs `run_cdc` (snapshot at an LSN, versioned backfill, CDC tail, `verify_and_repair`, freeze + cutover, reverse CDC); lag-aware shadow reads. |
| `cells.py` | `CellRouter`; rollout `Plan`s in waves; `expected_blast` (closed form) vs `simulate_rollouts`; shared fleet vs cells; shuffle sharding by enumeration vs $1/\binom{n}{k}$. |
| `service_graph.py` | Call-tree availability (closed form vs brute force over $2^n$ states); in-process vs remote-hop latency; fan-out tail; `monthly_bill` for a modular monolith vs 12 microservices. |
| `regions.py` | Failover loss = rate x mean lag; active-active LWW conflicts ($2\lambda^2 d$) vs simulation; write latency per strategy. |
| `architecture_check.py` | 28 checks in about 4 s against brute force, closed forms or invariants, with negative controls. |
| `saga_visual.py` | Terminal walkthrough: a saga compensating after a lost response and a refused payment, then one committing through an orchestrator crash after the pivot. |
| `make_figures.py` → `images/` | Draws the 7 figures from the module's own simulations (~25 s). |

### Suggested order

1. Read sections 1–3; run `python architecture/service_graph.py` (~3 s) and compare with section 1.
2. Read sections 4–5; run `python architecture/event_sourcing.py` (<1 s), then read
   `event_sourcing.py` top to bottom (`EventStore.append`, `BankAccount`, `Repository`, `execute`).
3. Read section 6; run `python architecture/saga_visual.py` (Enter at each step), then
   `python architecture/saga.py` (~1 s) to watch the broken variants leak money and seats.
4. Read sections 7–9 (workflow engines, data patterns, multi-tenancy).
5. Read section 10; run `python architecture/cells.py` (<1 s).
6. Read section 11; run `python architecture/regions.py` (~4 s).
7. Read section 12; run `python architecture/migration.py` (<1 s): naive ends divergent, CDC at zero.
8. Run `python architecture/architecture_check.py`: every claim so far, in ~4 s.
9. Read sections 13–16 (cost, ADRs, case studies, principal lens).
10. Answer the interview questions out loud, then do the exercises.

Redraw the pictures with `python architecture/make_figures.py`; run scripts from the repo root.

---

## 1. Monolith, modular monolith, microservices: what a boundary costs

**The problem.** One codebase, one database, 300 engineers: every deploy carries 40 teams' changes
and one team's memory leak pages everyone. The usual answer is "split it into microservices"; the
usual mistake is to believe the split is free. A boundary replaces a function call (nanoseconds, no
partial failure, one transaction) with a network call (milliseconds, fails independently, no shared
transaction). This section prices that trade.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Monolith** | One deployable, one database, modules call each other in-process | Simplest to build, test, debug and run; ACID transactions everywhere; cheapest | Coupling grows without enforced boundaries; deploys and incidents are shared; one scaling profile | Small team, product still changing shape, < ~50 engineers on the codebase |
| **Modular monolith** | One deployable, but code split into modules with *enforced* interfaces and data ownership (each module owns its tables) | Most benefits of boundaries (ownership, encapsulation) at in-process cost; easy to extract a module later | Still one deploy and one runtime; enforcement needs tooling (Shopify's Packwerk, section 15) | Default for most companies, including large ones |
| **Microservices** | Many independently deployable services, each owning its data, talking over the network | Independent deploys, scaling, tech choices and failure isolation; team autonomy at hundreds of engineers | Network latency and partial failure; no cross-service transactions (section 6); distributed debugging; per-service operational floor | Many teams that must ship independently; parts with very different scaling or reliability needs |

**Availability multiplies.** A request succeeds only if every service on its *required* path is up.
With independent failures, $n$ services each at availability $a$ give $a^n$:

```math
A_{\text{request}} = \prod_{i \in \text{required}} a_i \qquad 0.999^{10} = 0.990045 \;\Rightarrow\; 5{,}232 \text{ minutes down per year instead of } 526
```

`service_graph.py` checks this against brute force. The checkout call tree in `example_tree` has 6
required services (gateway, auth, cart, pricing, tax, payments) and 4 *optional* ones
(recommendations, reviews, ads, loyalty) that have a fallback:

```python
def tree_availability(node: Node) -> float:
    return node.availability * math.prod(tree_availability(c) for c in node.required)
```

Enumerating all $2^{10}$ up/down states gives the same 0.994015 as the closed form. Were the 4
optional services required, it would drop to 0.990045: **graceful degradation is worth as much
availability as removing four services.** Every dependency is either on the critical path (and must
be far more available than your SLO) or has a fallback (cached value, default, hide the widget).

**Latency adds, and the tail compounds.** `chain_latency` runs the same work (lognormal, median 2 ms
per step) in one process or with a remote hop between steps (median 0.6 ms of serialization, network
and sidecar proxies, plus a 0.2% chance of a 50 ms slow hop: a GC pause, a retransmission).
20,000 requests each:

| Sequential hops | Monolith p50 / p99 | Microservices p50 / p99 |
|---|---|---|
| 0 | 2.0 / 6.3 ms | 2.0 / 6.3 ms |
| 2 | 6.5 / 13.2 ms | 7.8 / 15.1 ms |
| 5 | 13.3 / 22.2 ms | 16.6 / **61.5** ms |
| 10 | 24.6 / 35.9 ms | 31.1 / **80.8** ms |

The median barely notices the hops (+0.6 ms each). The p99 jumps from 24.7 ms at 4 hops to 61.5 ms
at 5 because $1-(1-0.002)^5 = 0.996\%$: once roughly 1% of requests hit at least one slow hop, the
slow hop *is* the p99. That is the fan-out law of [`../estimation/`](../estimation/) applied to
depth, and it is why deep synchronous call chains are a smell.

![Availability and latency of a call path](images/composition.png)

**What to look at:** left, availability falls multiplicatively with each required
service; at 99.9% each, 50 services in series give 95.12% (25,646 minutes of downtime a
year), and even 99.99% each only gets 50 services to 99.50%. The black dot is the checkout tree,
99.40%, i.e. 6 required services; the 4 optional ones cost nothing. Right, the p50 lines of monolith
and microservices diverge slowly (+0.6 ms per hop), while the microservices p99 (red dashed) jumps
at 5 hops, the point where hops $\times$ 0.2% reaches about 1%.

**When to split (and when not).** Split a module out when you can name the force: (1) a team is
measurably blocked on shared deploys; (2) a very different scaling or hardware profile (GPU
inference, transcoding); (3) a different reliability or security posture (payments, a PII vault);
(4) its failure must not take down the rest. Don't split because "microservices scale better" (a
monolith scales horizontally too), to fix a messy codebase (you get a distributed mess), or before
the domain is understood (a wrong boundary costs far more to move across a network than in-process).

## 2. Finding boundaries: bounded contexts, aggregates and Conway's law

**The problem.** Split by technical layer (a "user service", an "email service" everything calls)
and every feature touches every service: a distributed monolith, with the costs of both styles and
the benefits of neither. Boundaries should follow the *domain*, so most changes stay inside one service.

**Domain-Driven Design** (Eric Evans, 2003) gives the vocabulary:

- **Bounded context**: a part of the domain inside which every term has one meaning. "Product" in
  Catalog has descriptions and photos; in Inventory, stock per warehouse; in Pricing, price rules. One
  shared `Product` table is the root of most coupling. Each context gets its own model and storage.
- **Aggregate**: a cluster of objects kept consistent in *one* transaction. `BankAccount` in
  `event_sourcing.py` is one: "balance never negative" is enforced inside `withdraw`, and the stream
  version serializes its updates. A transfer between two accounts is not an aggregate but a process
  (a saga, section 6). Keep aggregates small, reference others by ID, update one per transaction.
- **Context map**: how contexts relate: *shared kernel* (co-owned model, tight coupling),
  *customer/supplier*, *conformist* (take the upstream model as is), *anticorruption layer* (translate
  the upstream model so its changes don't leak in; essential when strangling legacy, section 12),
  *open host service / published language* (a stable API or event schema for many consumers).

```mermaid
flowchart LR
    Catalog["Catalog context<br/>product = text, images"]
    Inventory["Inventory context<br/>product = stock per warehouse"]
    Ordering["Ordering context<br/>order aggregate"]
    Payments["Payments context<br/>ledger, charges"]
    Legacy["Legacy ERP"]
    ACL["Anticorruption layer"]
    Catalog -- "published language:<br/>ProductPublished events" --> Ordering
    Inventory -- "customer/supplier:<br/>reserve stock API" --> Ordering
    Ordering -- "open host service:<br/>charge API" --> Payments
    Legacy --> ACL
    ACL -- "translated model" --> Inventory
```

**Conway's law** (Melvin Conway, 1968): a system's structure copies the communication structure of
the organization that builds it. If architecture and org chart disagree, the org chart wins over
time. The *inverse Conway maneuver* shapes teams around the architecture you want; *Team Topologies*
(Skelton and Pais, 2019) names stream-aligned, platform, enabling and complicated-subsystem teams and
aims to minimize the number of teams a change must cross.

**Heuristics.** Group what changes together (files that always change in the same PR belong in one
context); separate what differs in rate of change, owner, consistency need or compliance regime;
prefer boundaries where the data crossing is small and stable (`OrderPlaced{order_id, total}`) over
chatty "get everything about the user" calls. **When not to:** a CRUD tool or a one-team product
gains little from context-mapping ceremony; the ideas still help.

## 3. How services talk: sync vs async, API gateway, BFF and service mesh

**The problem.** If A calls B and waits, A is only as available as B (section 1), as fast as B's
tail, and a slow B fills A's thread pool until A falls over too (the cascading failure of
[`../reliability/`](../reliability/)). If A emits an event and moves on, A is decoupled from B, but
can't know the result now.

| Style | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Sync request/response** (REST, gRPC) | Caller blocks for the answer | Simple; immediate result and errors | Availability multiplies, latency adds; retries amplify load | Queries the user waits for; commands needing an answer now |
| **Async command** (queue) | Work enqueued for one consumer | Absorbs bursts; callee may be down | Result comes later; consumers must be idempotent | Slow or flaky work (email, transcoding) |
| **Async event** (pub/sub, log) | Producer announces a fact to any consumers | Add consumers without touching the producer | Flow is hard to see; ordering, duplicates, schema evolution | Propagating state across contexts; read models |

The usual mix: **sync for the user's critical path, async for everything after the response**. The
order service writes the order and an outbox row in one transaction, answers "accepted", and
payment, email and analytics react to `OrderPlaced` ([`../messaging/`](../messaging/)).

- **API gateway**: one external entry point for TLS, authentication, rate limiting and routing. Keep
  business logic out of it, or it becomes the bottleneck every team must change.
- **Backend for frontend (BFF)**: a thin API per client type (iOS, web, partners), owned by that
  client's team, aggregating backend calls into client-shaped responses, so generic services don't
  grow client-specific endpoints ([`../api_design/`](../api_design/) covers GraphQL as an alternative).
- **Service mesh**: a sidecar proxy (typically Envoy) next to every instance handles mTLS, retries,
  timeouts, load balancing and telemetry, configured by a control plane (Istio, Linkerd). Uniform
  policy in every language, at the cost of extra proxy hops (inside the 0.6 ms median hop of section
  1), CPU per pod (the "RPC + sidecars" bar of section 13) and a control plane that can itself fail.

```mermaid
flowchart LR
    Web["Web app"] --> BFFW["Web BFF"]
    Mobile["Mobile app"] --> BFFM["Mobile BFF"]
    BFFW --> GW["API gateway<br/>authN, rate limits, routing"]
    BFFM --> GW
    GW --> OrderSvc["Order service + sidecar"]
    GW --> CatalogSvc["Catalog service + sidecar"]
    OrderSvc -- "sync gRPC via mesh" --> PricingSvc["Pricing service + sidecar"]
    OrderSvc -- "outbox: OrderPlaced" --> Bus[("Event log")]
    Bus --> PaymentSvc["Payment service"]
    Bus --> EmailSvc["Email service"]
    CP["Mesh control plane"] -.-> OrderSvc
    CP -.-> PricingSvc
```

**When not to:** a gateway in front of one service is just latency; a BFF when you have one client is
just another deploy; a mesh for five services is more operational load than the libraries it replaces.

## 4. Event-driven architecture: three different things called "events"

"Event-driven" can mean three architectures with very different costs (Martin Fowler, 2017):

| Kind | Event carries | Pros | Cons | Use when |
|---|---|---|---|---|
| **Event notification** | "Something happened" + an ID | Tiny events; producer decoupled | Consumers call back: sync coupling returns | Triggering work elsewhere |
| **Event-carried state transfer** | The new state (`AddressChanged{id, address}`) | Consumers keep a local copy, work when the producer is down | Duplicated data; eventual consistency; schema evolution | Read-heavy consumers of another context's data |
| **Event sourcing** | Every state change, stored as the source of truth | Full history; time travel; new read models from old data | Schema changes, replay cost, harder queries, unfamiliar | Ledgers, audit-heavy and temporal domains |

Two distinctions interviewers probe. **Domain vs integration events**: domain events are internal
(`Withdrawn` inside the account); integration events are published contracts, versioned like an API.
Don't publish internal event-sourced events directly, or you freeze your internal model. **Commands
vs events**: a command (`ReserveSeat`) can be refused; an event (`SeatReserved`) is a fact.
Publication must be reliable (transactional outbox or CDC, [`../messaging/`](../messaging/)) and
consumers idempotent, because delivery is at-least-once. **When not to:** a user is waiting for the
result of a simple request, or nobody owns the event schemas and the consumer-lag dashboards.

## 5. Event sourcing and CQRS from scratch

**The problem.** An account table stores `balance = 120`. A customer disputes a March charge: what
was the balance then, and which operations produced it? UPDATE-in-place threw that away. Event
sourcing stores the operations and derives the state.

**The event store** is an append-only log of immutable events grouped into *streams* (one per
aggregate, e.g. `acct-042`), each with a version. Appending is a compare-and-set on that version
(`event_sourcing.py`):

```python
def append(self, stream, new, expected_version, schema=2):
    current = self.version(stream)
    if expected_version is not None and expected_version != current:
        raise ConcurrencyError(f"{stream}: expected v{expected_version}, store has v{current}")
```

This is **optimistic concurrency** on one stream: two clients load `acct-1` at v2 (balance \$100) and
both withdraw \$80; the first append wins (v3), the second is rejected. `execute` then *reloads and
re-decides*: with \$20 left, the withdrawal is refused. `concurrent_withdrawals` runs 300 such races:
300 conflicts and 0 overdrafts with the check; 300 overdrawn accounts out of 300 without it, the lost
update of [`../databases/`](../databases/). Commands validate and emit events; event handlers
(`apply`) never fail, because an event is a fact and history must stay replayable.

**CQRS.** The write side (aggregates) enforces invariants on one entity; the read side is any number
of **projections** folded from the global log, each shaped for one query (balances, statements, a
search index), each with a *checkpoint* so it can resume, and **rebuildable from position 0**: that
is how you add a read model next year or fix a buggy one. The check rebuilds `BalanceProjection` from
scratch and gets exactly the live projection (3 seeds, 4,473 events, 20% in a legacy schema). The
cost: read models lag the writes, so a writer may need read-your-writes (return the new state from
the command, or wait until the checkpoint passes the write's position).

**Snapshots.** Loading a stream of $k$ events costs $k$ applies, about $n/2$ on average over a
stream's life (2,500.5 for 5,000 events). A snapshot every $N$ events cuts a load to $k \bmod N$,
about $N/2$: 4.5 for $N = 10$, 24.5 for $N = 50$, 99.5 for $N = 200$, exactly what
`Repository.load` measures. Each snapshot is a write of cost $C$; with $r$ loads per appended event:

```math
\text{work per event} \approx r \cdot \frac{N}{2} + \frac{C}{N} \quad\Rightarrow\quad N^* = \sqrt{\frac{2C}{r}} \qquad (C = 50,\; r = 1 \Rightarrow N^* = 10)
```

![Replay cost vs snapshot interval](images/replay_snapshot.png)

**What to look at:** left, replay cost per load is a line of slope 1 in log-log space ($\approx N/2$),
the dots measured by `Repository.load` sit exactly on the closed form, and the red dotted line is the
no-snapshot cost of a 5,000-event stream (2,500 applies). Right, total work per appended event is
minimized at $N^* = \sqrt{2C/r}$: about 32 for 0.1 loads per event, 10 for 1, about 3 for 10. Most
streams are short (an order has tens of events) and need no snapshots at all: add them when you
measure slow loads.

**Schema evolution.** v1 of `Deposited` stored `{"amount": "12.50"}`; v2 stores integer cents. Never
rewrite the log: `upcast` converts v1 to v2 *on read*, so aggregates and projections only know v2; the
check replays a log whose money events are all v1 and gets the same state as the v2 log. Rules: add
only optional fields, never change a field's meaning (add an event type), keep upcasters pure
per-event functions, and copy-transform the store (section 12) for anything bigger.

**GDPR erasure vs an immutable log.** Keep personal data out of events (reference a deletable PII
store), or **crypto-shred**: encrypt personal fields with a per-person key and delete the key.
`KeyVault` shows the mechanism with a toy cipher: after `forget`, the owner reads `<erased>`, no
plaintext is in the log, the other people still decrypt and the rebuilt balances are unchanged.

**When not to use event sourcing.** CRUD data with no need for history; a team new to it on a
deadline; domains needing many ad-hoc cross-aggregate queries. Middle ground: a state table
plus an audit/outbox row in the same transaction.

## 6. Sagas: business transactions across services without 2PC

**The problem.** Booking a trip reserves a seat (flight service), a room (hotel service) and charges
a card (payment service), each with its own database. All three or none. Two-phase commit
([`../consensus/`](../consensus/)) needs every participant to support it, holds locks across the
network, and blocks if the coordinator dies at the wrong moment; card processors don't speak it.

**A saga** (Garcia-Molina and Salem, 1987) is a sequence of local transactions $T_1 \dots T_n$, each
committed in its own service, with a **compensating transaction** $C_i$ that semantically undoes
$T_i$; if $T_k$ fails, run $C_{k-1} \dots C_1$. You give up isolation to gain availability and
autonomy. Chris Richardson (*Microservices Patterns*, 2018) names three kinds of steps:
**compensatable** (reserve flight, reserve hotel: can be cancelled), the **pivot** (charge the card:
once it succeeds the saga only moves forward; put the riskiest or least reversible step here), and
**retriable** (confirm flight, confirm hotel: retried until they succeed, so they must have no
business reason to fail, which is why the holds come *before* the pivot).

| Style | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Choreography** | Each service reacts to the previous event and emits the next | No central component | The flow is implicit across services; hard to change, test, and decide who compensates | 2–3 stable steps, one team |
| **Orchestration** | An orchestrator commands each step and records progress in a durable log | Explicit flow, timeouts, visibility, one owner | One more component; risk of business logic creeping into it | Most multi-step processes |

**Three ingredients make it correct.** `saga.py` attacks an orchestrator with lost requests (nothing
executed), lost responses (executed, but the caller can't know) and crashes after any log write.

1. **A durable log written before acting.** Every decision (`step_started`, `step_done`,
   `step_failed`, `compensating`, `comp_done`, `committed`) is appended to the `SagaLog` first; a new
   orchestrator calls `rebuild(log)` and continues. The check crashes the orchestrator after *each*
   of the 23 log records of a committing and a compensating saga: same outcome every time.
2. **Idempotent steps.** Retries reuse the key (`trip-7:charge_payment`); the service returns the
   stored result instead of charging twice ([`../api_design/`](../api_design/)).
3. **Compensate what you started, not what you know succeeded.** If the hotel call timed out three
   times, the room may be held: run the compensation anyway. Cancel is idempotent and leaves a
   **tombstone** for a reservation that never arrived, so a delayed reserve with that key is refused.
   A *definitive refusal* (sold out, insufficient funds) needs no compensation: thanks to the
   idempotency key, nothing happened.

```python
except (BusinessError, GiveUp) as e:
    # A refusal is definitive: thanks to the idempotency key, nothing happened.
    # Giving up after timeouts is not: the step may have executed.
    self.log.append(self.crash, saga=saga_id, type="step_failed", step=i,
                    reason=str(e) or "gave up", definitive=isinstance(e, BusinessError))
```

```mermaid
sequenceDiagram
    participant O as Orchestrator
    participant L as Saga log
    participant F as Flight
    participant H as Hotel
    participant P as Payment
    O->>L: step_started 1
    O->>F: reserve, key trip-A:reserve_flight
    F-->>O: hold created
    O->>L: step_done 1, step_started 2
    O->>H: reserve, key trip-A:reserve_hotel
    Note over H,O: executed, response lost
    O->>H: retry with the same key
    H-->>O: same hold, from the idempotency table
    O->>L: step_done 2, step_started 3
    O->>P: charge 900, key trip-A:charge_payment
    P-->>O: refused, insufficient funds
    O->>L: step_failed 3 definitive, compensating
    O->>H: cancel trip-A:reserve_hotel
    O->>F: cancel trip-A:reserve_flight
    O->>L: compensated
```

That is part 1 of `saga_visual.py`. Over 1,000 random sagas in the check (10% lost requests, 10%
lost responses, 354 orchestrator crashes), 688 commit, 312 compensate and **0** violate the
invariants: a committed trip has exactly one confirmed seat, one confirmed room and one charge; a
compensated trip has none; customers' plus merchant's money is conserved; no seat is held by nobody.

![Saga outcomes vs fault rate](images/saga_outcomes.png)

**What to look at:** left, with all three ingredients the committed/compensated split (about 60/40,
from sold-out flights and insufficient funds) barely moves as timeouts go from 0% to 30%; only the
work grows, from 4.92 to 6.59 network calls per saga. Right, remove one ingredient and money or
seats leak: without idempotency keys, retried reserves and charges execute twice (6% of sagas
violate the invariant at 5% timeouts, 35% at 30%); without a durable log, a 2% crash chance per log
write abandons 62 of 300 sagas and leaves 16% with a seat or room held forever.

**Isolation countermeasures** (Richardson), because other transactions see half-done sagas:
**semantic lock** (the hold's `held` status says "taken, maybe"; it needs a TTL so a lost saga can't
lock inventory forever, see [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md));
**commutative updates** (debit/credit amounts, not "set balance"); **pessimistic view** (order steps
so the worst anomaly can't hurt: reserve before charging, refund before releasing); **reread value**
(the version check of section 5).

**When not to use a saga.** Steps in one database: use a transaction. Steps that need strict
isolation: the data probably belongs in one service. Sagas on every request: your services are too
fine-grained.

## 7. Workflow engines and durable execution

**The problem.** A production orchestrator also needs durable timers ("release the hold after 15
minutes"), human steps, versioning of running instances, visibility ("every trip stuck in
compensating") and a replicated log. Teams that hand-roll it rebuild the same engine, badly.

**Durable execution** engines (Cadence, created at Uber; Temporal, by Cadence's creators; AWS Step
Functions; Azure Durable Functions; Netflix Conductor) provide it. In the Cadence/Temporal model you
write the workflow as ordinary code; each side effect is an **activity** run with a timeout and retry
policy, its result recorded in the workflow's **event history** (our `SagaLog`). When a worker dies,
another **replays** the code against the history: finished activities return their recorded results,
so the code fast-forwards to where it stopped (`rebuild` + `resume`, generalized). That requires
**deterministic** workflow code: no direct clocks, randomness or I/O, and explicit versioning when
code changes under running workflows. Timers are records, so sleeping 30 days costs nothing.

Step Functions instead runs a declared state machine and, for standard workflows, bills per state
transition (on the order of \$25 per million at list price). Section 13 does the arithmetic: 10
transitions per request at 100 req/s is about \$64,800 a month, the root of the Prime Video case
(section 15). **When not to use one:** millisecond request paths (each step adds a persistence round
trip) and per-item processing of high-volume data (use a stream processor,
[`../stream_processing/`](../stream_processing/)). A hand-rolled table + poller is fine for one or
two simple flows.

## 8. Distributed data patterns: database per service, composition, outbox, CDC

**The problem.** Services sharing a database are coupled through its schema: one team's migration
breaks another's queries, one slow query hurts everyone. So **each service owns its data** and
exposes it only via its API or events. Then: how do you query across services and publish changes
atomically?

| Pattern | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Database per service** | Own schema; no cross-service joins or foreign keys | Independent evolution and scaling | Cross-service queries and invariants move into code | Default |
| **API composition** | A composer calls several services and joins in memory | Simple, fresh | Slowest call wins; availability multiplies | Small results on the critical path |
| **CQRS read model** | Subscribe to others' events, keep a denormalized local copy | Fast local queries, isolated from producers | Eventually consistent; one more copy to repair | Search, dashboards, feeds |
| **Transactional outbox** | State + event row in one local transaction; a relay publishes | No dual write | Extra table and relay; at-least-once | Publishing domain events |
| **CDC** | Tail the database's replication log | No app changes; sees every write | Leaks the internal schema unless transformed | Migrations (section 12), search/analytics feeds |

The anti-pattern behind all of these is the **dual write** (write the database, then the broker or a
second database, from application code): a crash or error in between leaves them inconsistent with
no record. Section 12 measures how inconsistent. Analytics belongs in a separate store fed by CDC or
events ([`../stream_processing/`](../stream_processing/)), never in queries against services' OLTP
databases.

## 9. Multi-tenancy: silo, pool and bridge

**The problem.** 10,000 customers, one team. A stack per tenant is impossible to operate; one shared
stack is cheap until a tenant's spike or runaway query hurts everyone (the **noisy neighbour**) or a
regulated customer demands isolation.

| Model | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Silo** | Dedicated stack (account, database, compute) per tenant | Strongest isolation; per-tenant cost, upgrades and residency | Expensive; N stacks to run | Few large or regulated tenants |
| **Pool** | Everything shared; rows tagged with `tenant_id` | Cheapest; best utilization | Noisy neighbours; a filtering bug leaks data; blast radius = all | Many small tenants |
| **Bridge** | Shared stateless tiers, separate data, or pool + silo tier for big tenants | Balances cost and isolation; tenants can move tiers | Two models to operate | Most real SaaS |

A pooled design needs tenant context enforced at the data layer (row-level security or `tenant_id` in
every partition key, not a `WHERE` clause someone forgets), **per-tenant quotas**
([`../reliability/`](../reliability/)), per-tenant metrics, and a way to *move* a tenant without
downtime (section 12, scoped to one tenant). Cells (section 10) are pools of bounded size.

## 10. Cell-based architecture, blast radius and shuffle sharding

**The problem.** Some bad change, poison request or overloaded dependency will eventually get past
your tests and canaries. In one shared fleet it reaches every customer. The useful question is how
many customers any single failure can reach, and for how long: the **blast radius**.

**Cells.** Run $C$ identical, independent copies of the whole stack (compute, caches, databases,
queues), each serving a fixed subset of tenants, sharing nothing but a thin **cell router** and the
control plane. A failure inside a cell (bad deploy, corrupted cache, overloaded database, poison
tenant) reaches $1/C$ of tenants. Cells also bound *scale*: you load-test the maximum cell size once
and grow by adding cells, not by pushing one into untested territory.

```mermaid
flowchart TD
    Client["Clients"] --> Router["Cell router<br/>tenant to cell table"]
    Router --> C1["Cell 1<br/>app + cache + DB"]
    Router --> C2["Cell 2<br/>app + cache + DB"]
    Router --> CN["Cell N<br/>app + cache + DB"]
    CP["Control plane<br/>deploys in waves, places tenants"] -.-> C1
    CP -.-> C2
    CP -.-> CN
    CP -.-> Router
```

`CellRouter` in `cells.py` is one table plus a placement rule (least-loaded cell with room; "all
cells full" means add a cell). Placing 1,000 tenants, 2% of them ten times bigger, into 20 cells of
80 units gives loads between 57 and 67. The router is touched by every request, so it must be the
simplest, most available thing in the system: a small replicated table cached at the edge, changing
only when a tenant moves (section 12's recipe, for one tenant's data).

**Deploying in waves.** Roll out to 1 canary cell, then 2, 4, 6 and 7 of 20, 60 minutes apart. If a
bad change is detected after an exponential time $X$ with mean $D$ from the first wave and rolled
back in $R$ minutes, wave $i$ (start $a_i$, weight $w_i$) is exposed iff $X > a_i$, and
$\mathbb{E}[(X-a)^+] = D e^{-a/D}$, so:

```math
\mathbb{E}[\text{tenants affected}] = \sum_i w_i\, e^{-a_i/D} \qquad
\mathbb{E}[\text{tenant-minutes}] = \sum_i w_i\, e^{-a_i/D}\,(D + R)
```

With $D = 30$, $R = 15$: $0.05 + 0.1e^{-2} + 0.2e^{-4} + 0.3e^{-6} + 0.35e^{-8} = 0.0500 + 0.0135 +
0.0037 + 0.0007 + 0.0001 = 6.8\%$ of tenants and 3.1 tenant-minutes per tenant, versus 100% and 45 for
an all-at-once deploy. 20,000 Monte Carlo incidents give the same numbers (the check allows 2% error
and measures 0.30%).

![Blast radius](images/blast_radius.png)

**What to look at:** left, one incident detected at minute 100. All-at-once and waves on a shared
fleet both put *every* tenant in front of errors (each tenant's requests are spread over all hosts,
so 5% bad hosts means about 5% errors for everyone); with cells only the 3 exposed cells' tenants
(15%) see errors. The share of failing *requests* is the green line in both cases: cells don't
reduce a deploy's error-minutes, they concentrate them on fewer customers, which is what makes a
poison tenant survivable. Middle, closed form (lines) vs simulation (dots): waves only help while
detection beats the bake time; at a mean time-to-detect of 240 minutes, 52% of tenants are hit
anyway. **Invest in detection before adding waves.** Right, poison-tenant blast radius: everyone,
one in 20, or $1.3 \times 10^{-8}$.

**Shuffle sharding** (Amazon Builders' Library). Within a cell, tenants share fate. Instead give each
tenant a random $k$ of $n$ workers. A poison tenant kills its $k$ workers; another tenant is fully
down only if its $k$ workers are exactly those, and degraded if it shares at least one:

```math
P(\text{fully down}) = 1 \Big/ \binom{n}{k} \qquad P(\text{degraded}) = 1 - \binom{n-k}{k} \Big/ \binom{n}{k} \qquad n = 100, k = 5:\ \frac{1}{75{,}287{,}520} \approx 1.3 \times 10^{-8}
```

For $n = 8, k = 2$: 28 shards, 1/28 fully down, 13/28 degraded. The check enumerates every shard for
(8,2), (10,3) and (12,4) and matches both formulas exactly; with 20,000 random tenants on (100,5),
4,595 share a worker with the poison tenant (4,608 expected) and none lose all five. Degraded tenants
survive if clients retry another of their workers ([`../networking/`](../networking/)).

**Costs, and when not to.** Each cell carries fixed overhead (databases, caches, monitoring);
cross-cell features (global search, global uniqueness) need a global service that reintroduces shared
fate; rebalancing tenants is a data migration. Use cells when "all customers down" is an existential
event: large multi-tenant control planes, payments, identity.

## 11. Multi-region: active-passive, active-active and data residency

**The problem.** Regions fail, distant users pay 100–200 ms round trips, and some laws keep data in a
country. Several regions fix this and create the hardest consistency problem in the course: two
copies, a speed-of-light delay, and writes on both sides. Two numbers frame it: **RTO** (time to
recover) and **RPO** (recent data you may lose).

**Active-passive.** One region takes writes and replicates them asynchronously. If each write
arrives after a random delay with mean $L$, the writes in flight when the active region dies are
lost; at rate $\lambda$, for *any* delay distribution:

```math
\mathbb{E}[\text{writes lost}] = \lambda \int_0^\infty P(\text{delay} > s)\, ds = \lambda L
```

`regions.py` measures 49.8 at 100 writes/s with $L = 0.5$ s (formula 50) and 499.8 at 1,000 writes/s
(500); even at 10 writes/s and 0.1 s, a failover loses something 65% of the time ($1 - e^{-1} = 63\%$).
RPO = 0 needs synchronous replication (a cross-region RTT on every write) or cross-region consensus
([`../consensus/`](../consensus/)).

**Active-active.** Both regions accept writes. Writes at $t_a, t_b$ are concurrent if
$|t_a - t_b| < d$ (neither has seen the other). With Poisson rates $\lambda_A, \lambda_B$ on one key:

```math
\text{concurrent pairs/s} = 2\,\lambda_A \lambda_B\, d \qquad
\text{lost under LWW/s} = \lambda_A (1 - e^{-\lambda_B d}) + \lambda_B (1 - e^{-\lambda_A d})
```

(an A write is silently overwritten iff a later B write lands within $d$). Ten simulated hours at 0.5
writes/s per region: 3,609 pairs at 200 ms (formula 3,600) and 3,447 lost writes (3,425.9); at 1 s,
17,991 pairs (18,000) and 14,233 lost (14,164.9).

![Multi-region conflicts and failover loss](images/multi_region.png)

**What to look at:** left, lost writes per hour on one key grow linearly with the delay and
quadratically with the write rate: at 2 writes/s per region and 100 ms, about 2,600 writes an hour
are silently discarded by last-writer-wins; at 0.1 writes/s, a handful. Hot keys conflict, cold keys
almost never. Right, failover loses exactly rate $\times$ lag: 1,000 writes/s with 1 s of lag is 1,000
writes gone, a number to write next to "async replication" in the design doc.

| Conflict option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **LWW** | Highest timestamp wins (how DynamoDB global tables reconcile in their default, multi-Region eventual consistency mode) | Simple; converges | Silently drops concurrent writes; clock skew | Idempotent overwrites: profiles, sessions |
| **CRDTs / merge** | Concurrent updates merge deterministically ([`../replication/`](../replication/)) | No lost updates for supported ops | Only some operations fit; metadata | Counters, sets, carts, collaboration |
| **Single-home per key** | Each record's home region owns its writes; others forward | No conflicts; per-key strong consistency | Remote writes pay the RTT | Most user-owned data |
| **Synchronous / consensus** | Commit across regions (Spanner-style; DynamoDB's multi-Region strong consistency mode, GA 2025, replicates synchronously to a quorum of Regions for RPO 0) | Linearizable; RPO = 0 | RTT on every write; cost | Money, inventory, uniqueness |

`write_latency` for a user in region B (5 ms local, 70 ms cross-region RTT): active-passive 75 ms,
active-active 5 ms, single-home with 90% of keys homed locally 12 ms, which is why single-home is the
common default. **Data residency** (GDPR transfer rules, in-country storage laws) means partitioning
by jurisdiction like a cell, keeping global services free of personal data, and region-scoping every
replication stream and backup. **When not to go multi-region:** if multi-AZ in one region meets the
SLO, active-active's 2x infrastructure, cross-region egress, conflict handling and a failover path
that rots unless exercised rarely pay off. Climb the ladder: tested cross-region restore, then
active-passive, then active-active only where needed.

## 12. Migrations: strangler fig, expand/contract, and dual writes vs CDC

**The problem.** Every architecture here is eventually wrong for its company, and the system can't
stop while you change it. Most architecture work is getting there with zero downtime, zero data loss
and a way back at every step.

- **Strangler fig** (Martin Fowler): put a routing layer in front of the legacy system, re-implement
  one slice at a time behind it, route each slice to the new system when ready, delete the old code
  when nothing routes to it. An anticorruption layer (section 2) keeps the legacy model out.
- **Branch by abstraction**: put an interface in front of the component, move callers to it, add the
  new implementation behind a flag, switch gradually, delete the old one. No long-lived branch.
- **Expand / contract** (parallel change) for schemas and APIs: (1) expand: add the new column or
  field, write both, read the old; (2) backfill; (3) switch reads, verify; (4) contract: stop writing
  the old shape, drop it a release later. Every step is backward compatible, so each can be rolled
  back ([`../api_design/`](../api_design/) applies the same rule to APIs and event schemas).

**Moving live data.** `migration.py`: 2,000 keys, 20 writes per tick (10% deletes, 80% to the hottest
20% of keys), migration from tick 10, cutover at tick 90, 1% of writes to the new store fail.

*Naive: dual write + blind backfill.* The app writes old then new (a failed second write is logged
and dropped); a job copies batches old to new. The simulator counts three bugs: **27 lost writes**
(the dual write failed; nothing repairs them); **22 stale overwrites** (the backfill reads `v1`, the
app writes `v2` to both, the backfill writes `v1` over `v2`); and **5 resurrected deletes** (the same
race where `v2` is a delete). After cutover 9 keys still differ, and every seed in the check diverges.

*CDC + versioned backfill + verify.* The app writes **only the old store**. The migration takes a
consistent snapshot at log position (LSN) $s$, tails the change log from $s$, copies the snapshot in
batches, and makes every write into the new store conditional on the version:

```python
def put_if_newer(self, key, value, version) -> bool:
    cur = self.data.get(key)
    if cur is not None and cur[1] >= version:
        return False
    self.put(key, value, version)
    return True
```

so backfill and CDC may arrive in any order, any number of times; deletes are versioned tombstones
and can't be resurrected; a failed apply is retried, turning failures into **lag**, never divergence.
Then **verify** (range hashes, then keys in mismatching ranges, repair from the source of truth),
**cut over** (freeze writes for one tick, drain the lag to 0, switch), and keep **reverse CDC** new to
old for the rollback window. The CDC consumer is also taken down for ticks 65–72: the backlog reaches
160 changes and 139 keys diverge at tick 72, then it drains and divergence returns to 0 with no
repair. Final divergence is 0 on every seed, also with 5% apply failures, and the old store stays
identical after cutover.

![Migration divergence over time](images/migration.png)

**What to look at:** left (log scale), both strategies start with all 2,000 keys missing and converge
during the backfill; when it ends at tick 59, CDC drops to 0 while naive drops to 15 and then wanders
between about 8 and 13 forever: each lost write or stale overwrite is permanent until that key is
written again. Right (linear, after the backfill), the CDC divergence spike during the consumer
outage tracks the backlog (dashed) exactly and heals itself. *Lag is a delay; dual-write loss is
corruption.*

**Shadow (dark) reads.** Before switching reads, serve a sample from both stores and compare. Naive:
11 unexplained mismatches in 1,550 reads (0.71%), the signal not to cut over. CDC: 34 mismatches,
*all* on keys with a change still in the backlog, which `shadow_read` classifies as lag: 0
unexplained. Real comparators need the same discipline, or lag noise hides real bugs. **Shadow
traffic** does this for whole services: mirror requests to the new one and compare responses.

```mermaid
stateDiagram-v2
    [*] --> Snapshot: record LSN s
    Snapshot --> Backfill: versioned writes
    Backfill --> CatchUp: CDC tail from s
    CatchUp --> Verify: lag near 0
    Verify --> Repair: range hashes differ
    Repair --> Verify
    Verify --> ShadowReads: no unexplained diffs
    ShadowReads --> Cutover: freeze, drain, switch
    Cutover --> RollbackWindow: reverse CDC
    RollbackWindow --> Contract: retire old store
    RollbackWindow --> Snapshot: problem found, switch back
    Contract --> [*]
```

If you can't freeze writes even briefly, cut over per key range, per tenant or per cell, or fence
writers with a lease token so only one store is writable at a time. Design the rollback before the
cutover: once the new store has taken writes the old one hasn't seen, going back loses them unless a
reverse stream exists. **When not to:** if a few minutes of maintenance window are acceptable, a
stop-the-world copy plus verification is simpler and has fewer failure modes.

## 13. Platforms and cost: containers, Kubernetes, serverless, FinOps

**Platforms, briefly.** Containers package a service; **Kubernetes** schedules, restarts, scales and
rolls them out, which makes the per-service operational floor uniform, at the price of a complex
system to run and bin-packing waste. **Serverless** bills per request and compute-second and scales
to zero: ideal for spiky or low-volume work, expensive at sustained volume, with cold starts. Busy
most of the day: reserved capacity; idle most of the day: pay-per-use.

**Cost is an architecture property.** `service_graph.monthly_bill` prices 2,000 req/s with 30 KB
responses (5.18 billion requests a month) at approximate list prices (vCPU-hour \$0.048, inter-AZ
\$0.01/GB each direction, internet egress \$0.09/GB, storage \$0.10/GB-month; check current prices):

| Line item | Modular monolith | 12 microservices | Arithmetic |
|---|---|---|---|
| Compute, business logic | \$1,402 | \$2,002 | 20 busy vCPU (2,000 x 10 ms); / 50% target = 40 vCPU x 730 h x \$0.048 |
| Compute, RPC + sidecars | \$0 | \$961 | +9.6 busy vCPU (8 calls x 0.6 ms); 29.6 / 35% = 85 vCPU |
| Cross-AZ traffic | \$0 | \$3,318 | 5.18e9 x 8 calls x 6 KB = 249 TB x 2/3 cross-AZ x \$0.02 |
| Internet egress | \$13,997 | \$13,997 | 5.18e9 x 30 KB = 155.5 TB x \$0.09 |
| Storage | \$500 | \$500 | 5 TB x \$0.10 |
| **Total** | **\$15,898** | **\$20,778** | +31% for the same product |

![Cost breakdown](images/cost_breakdown.png)

**What to look at:** left, egress is 88% of the monolith's bill: **egress is the surprise** in most
cloud bills, and its lever is a CDN, compression and smaller payloads
([`../networking/`](../networking/)), not the service architecture. The microservices premium is
mostly cross-AZ chatter (\$3,318, more than all business-logic compute), removed by same-AZ routing or
coarser calls. Right, per-transition orchestration at \$25 per million transitions: 10 per request
costs \$648 a month at 1 req/s and \$64,800 at 100 req/s, versus a compute floor of a few hundred
dollars in-process. Per-request pricing grows linearly forever; keep per-step services at per-job
granularity. Put a monthly \$ figure with its arithmetic and the top three levers in every design doc.

## 14. Architecture decision records

An **ADR** (Michael Nygard, 2011) is a short, immutable record per significant decision, stored with
the code; a later ADR *supersedes* it. It stops teams from cargo-culting or blindly reversing
decisions whose reasons nobody remembers.

```text
ADR-012: Orchestrated saga on a workflow engine for trip booking
Status: Accepted (supersedes ADR-007, choreographed booking events)
Context: flight, hotel, payment owned by 3 teams; choreography caused 4 orphaned-hold incidents in
  6 months; nobody can see a booking end to end; ~40 bookings/s peak.
Decision: one workflow per booking: reserve flight, reserve hotel (15-min hold TTL), charge (pivot),
  confirm both (retriable); idempotency key = booking_id:step.
Consequences: + explicit flow, timeouts, visibility. - workflow engine becomes tier-0;
  - transition cost at 40/s x 8 transitions; - booking team owns the orchestrator.
Alternatives: choreography + reconciler (still implicit); 2PC (provider has no prepare phase).
Revisit if: > 1,000 bookings/s or engine p99 step latency > 50 ms.
```

What makes it useful: *context* (the forces then), *consequences* (including the bad ones accepted)
and a *revisit trigger*. Templates are in [`../principal/`](../principal/). Skip ADRs for reversible,
local choices; write them for decisions that are expensive to reverse or cross team boundaries.

## 15. Case studies

### Amazon: from a monolith to services and "you build it, you run it"

- **Context:** Amazon.com began as a two-tier monolith; by the mid-2000s a page was assembled from
  many services.
- **Problem:** the monolith and its shared databases bottlenecked both the system and the teams.
- **What they did:** services own their data and are reachable *only* through their interfaces, with
  no outside database access (sections 1, 2, 8); small teams ("two-pizza teams") own services end
  to end, operations included. Steve Yegge's widely circulated 2011 "platforms rant" recounts an
  internal mandate along these lines from around 2002.
- **Trade-off / what it cost:** years of migration, heavy investment in deployment and monitoring
  tooling, distributed-systems complexity everywhere.
- **Lesson for your interviews:** "The boundary that matters is data ownership: two services sharing
  tables are one service with two deploys."
- **Source:** "A Conversation with Werner Vogels", ACM Queue, 2006; Steve Yegge, "Stevey's Google
  Platforms Rant", 2011 (a personal post, not an official Amazon document).

### Uber: domain-oriented microservice architecture (DOMA)

- **Context:** by 2020 Uber ran on the order of a couple of thousand microservices.
- **Problem:** finding the right service, understanding call paths and shipping features that touched
  many services had become slow.
- **What they did:** grouped services into **domains**, each entered through one **gateway** (a
  bounded context with an open host service, section 2), arranged in **layers** with dependencies
  pointing only downward, plus **extension points** so other teams can extend a domain without
  changing its core.
- **Trade-off / what it cost:** a re-organization of ownership and APIs; gateways add a hop.
- **Lesson for your interviews:** "At scale the unit of architecture is the domain: fewer, stable
  interfaces between groups of services."
- **Source:** "Introducing Domain-Oriented Microservice Architecture", Uber Engineering blog, 2020.

### Segment: goodbye microservices

- **Context:** Segment delivers customer events to many third-party destinations and had split
  delivery into one service and queue per destination, over a hundred of them.
- **Problem:** shared libraries drifted apart across services, each service needed its own scaling
  tuning, and operational load grew with every new destination.
- **What they did:** merged the destination services into **one service** in one repository, with
  consistent library versions and tests that replay recorded traffic; delivery isolation moved to a
  separate queuing system.
- **Trade-off / what it cost:** one destination's bug can now affect the shared service.
- **Lesson for your interviews:** "Per-entity services multiply the operational floor (section 13)
  faster than they add value; isolate only where you need it."
- **Source:** Alexandra Noonan, "Goodbye Microservices: From 100s of problem children to 1
  superstar", Segment engineering blog, 2018.

### Amazon Prime Video: a monitoring pipeline back to a monolith

- **Context:** a service that inspects video streams for audio/video quality defects.
- **Problem:** the first version orchestrated components with Step Functions, with several state
  transitions per second of every stream, and passed video frames between components through S3; it
  hit scaling limits well below target load and was expensive.
- **What they did:** moved the components into one process where frames pass in memory, and scaled by
  running many copies; the team reported infrastructure costs reduced by over 90%.
- **Trade-off / what it cost:** components can no longer scale independently.
- **Lesson for your interviews:** "Per-step pricing at per-item granularity grows linearly with traffic
  (section 13). Match orchestration granularity to the job, not the frame."
- **Source:** Marcin Kolny, "Scaling up the Prime Video audio/video monitoring service and reducing
  costs by 90%", Prime Video Tech blog, 2023.

### Shopify: a modular monolith enforced by tooling

- **Context:** Shopify's core is one of the largest and oldest Ruby on Rails codebases.
- **Problem:** any code could call any other code; changes had surprising effects, onboarding was slow.
- **What they did:** chose a **modular monolith** (section 1): components by business domain with
  public interfaces, enforced by **Packwerk**, an open-source static analyzer that reports dependency
  and privacy violations between components so they can be tracked and driven down.
- **Trade-off / what it cost:** still one deploy and runtime; enforcement is gradual.
- **Lesson for your interviews:** "Get boundaries right in-process first; extracting a well-bounded
  module later is cheap, fixing a wrong boundary across a network is not."
- **Source:** Kirsten Westeinde, "Deconstructing the Monolith", Shopify Engineering, 2019; "Enforcing
  Modularity in Rails Apps with Packwerk", Shopify Engineering, 2020.

### Slack: migrating to a cellular architecture

- **Context:** Slack runs in AWS across multiple availability zones (AZs).
- **Problem:** an incident where degraded networking in one AZ (a partial, "gray" failure) hurt users
  across the service showed they couldn't quickly take an AZ out of service.
- **What they did:** made AZs **cells** (section 10): services talk to dependencies in their own AZ,
  and the edge can **drain** an AZ quickly; migrated service by service.
- **Trade-off / what it cost:** spare capacity to absorb a drained AZ; a long cross-team migration.
- **Lesson for your interviews:** "Make the response to a partial failure a routing change you can
  make in minutes, not a debugging session."
- **Source:** "Slack's Migration to a Cellular Architecture", Slack Engineering blog, 2023; AWS
  Well-Architected, "Reducing the Scope of Impact with Cell-Based Architecture", 2023.

### Outage: AWS Kinesis us-east-1, November 2020

- **Context:** Kinesis Data Streams in us-east-1, a dependency of other AWS services (the summary
  names Cognito and CloudWatch among them).
- **Problem:** adding capacity to the front-end fleet pushed every front-end server over an OS thread
  limit, because each server kept a thread per other server: a resource growing with fleet size,
  invisible until the threshold. Requests couldn't be routed and the impact cascaded for most of a day.
- **What they did:** per the public summary, move to larger servers (fewer servers, fewer threads),
  alarm on thread consumption, and **accelerate the cellularization** of the front-end fleet, so no
  fleet's size or change can affect every customer (section 10).
- **Trade-off / what it cost:** cells add routing and capacity overhead; the outage cost far more.
- **Lesson for your interviews:** "Anything that grows with N inside a fleet (connections, threads,
  gossip) is a cliff. Cells cap N and cap the blast radius of crossing it."
- **Source:** "Summary of the Amazon Kinesis Event in the Northern Virginia (US-EAST-1) Region", AWS,
  November 2020.
- **Full analysis:** [`case_studies/postmortems.md`, incident 12](../case_studies/postmortems.md#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25): timeline, contributing factors and every fix.

### Stripe: online migrations at scale

- **Context:** Stripe changed the data model of a core object (subscriptions) while serving payments.
- **Problem:** many code paths used the old model; downtime was impossible and mistakes would corrupt
  billing.
- **What they did:** four phases: dual-write old and new, move reads to new, move writes to new only,
  remove old data; with a backfill of existing records and verification that both sides agree before
  each switch (section 12).
- **Trade-off / what it cost:** a long migration with temporary double writes and verification tooling.
- **Lesson for your interviews:** "Dual writing is only safe with a backfill and verification before
  you trust the new side, and every phase must be reversible."
- **Source:** Jacqueline Xu, "Online migrations at scale", Stripe blog, 2017.

## 16. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Service boundaries | Splits by entity; microservices by default | Splits by bounded context and data ownership; computes the call path's availability and latency | Starts from team topology and rate of change; modular monolith unless a named force requires a split; plans how boundaries evolve over 3 years |
| Cross-service consistency | "Use a distributed transaction" | Saga with compensations, idempotency keys, outbox | Places the pivot deliberately; holds with TTLs plus reconciliation; moves boundaries so key invariants stay inside one aggregate |
| Blast radius | Retries and health checks | Bulkheads, timeouts, circuit breakers, multi-AZ | Cells, shuffle sharding, rollout waves with a computed blast radius; invests in time-to-detect because it dominates the math |
| Migration | Big-bang cutover | Dual write + backfill | CDC + versioned backfill + verification + shadow reads + reversible cutover, each phase shippable alone |
| Cost and org | Not mentioned | Instance counts; "each team owns a service" | \$ per month with arithmetic, egress and cross-AZ called out, unit economics; Conway's law used deliberately, on-call staffed |

- **The question behind the question.** "Should we use microservices?" means "what is slowing this
  organization down, and is it the architecture?" Answer with the measured bottleneck, not a style.
- **Decisions age.** A boundary right for 50 engineers is wrong for 500. Say how the design evolves:
  modular monolith now, with ownership and data separation enforced so likely extractions are cheap.
- **Consistency is a product decision.** "Eventually consistent" needs a number (lag p99) and a UX
  story (read-your-writes, pending states, reconciliation). Ask what the business does today when two
  systems disagree; the architecture should shrink that manual process, not deny it.
- **Blast radius is a number.** "A bad deploy reaches 5% of tenants in the first hour; a poison tenant
  takes one cell of 20." Then name the residual shared fate (router, control plane) and protect it
  with static stability: the data plane keeps serving on the last known configuration.
- **Migrations are the job.** A target diagram without a phased, reversible path is half an answer.
- **Lead with the dominant cost term.** The microservices premium in section 13 (about \$4,900 a month)
  is noise next to one engineer and decisive at 100x; egress (\$14,000) dominated either way.
- **Ownership is architecture.** Three new services are three new on-call duties; if the org can't
  staff them, the design is wrong.

## 17. Practical tips, debugging and common interview mistakes

- **"p99 doubled after we split the service."** Count the sequential hops on the hot path and
  multiply by the per-hop tail probability (section 1): five hops with a 0.2% slow-hop rate put the
  slow hop in the p99. Fix: parallelize independent calls, collapse chatty ones, cache
  reference data, or merge the services.
- **Orphaned holds or "stuck" sagas.** Look for a step without an idempotency key, a compensation
  that is not idempotent, or an orchestrator whose state is not durable. Add a reconciliation job
  that finds sagas older than their deadline and drives them to a terminal state.
- **Shadow reads show mismatches.** Classify them first: lag (the key has an unapplied change) vs
  real divergence (section 12). Alert only on the second.
- **Interview mistakes:** proposing microservices before knowing the team size; drawing a box per
  noun; "use a distributed transaction" across services; dual writes to a database and a queue; no
  answer for "what happens if this call times out?"; multi-region active-active with no conflict
  story; a migration with no rollback; cells with a shared database behind them.

## 18. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. Monolith vs modular monolith vs microservices?
   <details><summary>Answer</summary>

   A monolith is one deployable with in-process calls and usually one database. A modular monolith is
   one deployable whose modules have enforced interfaces and own their tables. Microservices deploy
   independently, own their data and talk over the network: independent deploys, scaling and
   isolation, paid for with latency, partial failure and no cross-service transactions.

   </details>
2. Ten services on the critical path at 99.9% each: request availability?
   <details><summary>Answer</summary>

   $0.999^{10} = 0.990045$: about 5,232 minutes down a year instead of 526. Cut required
   dependencies, add fallbacks that make them optional, move work off the synchronous path.

   </details>
3. Bounded context vs aggregate?
   <details><summary>Answer</summary>

   A bounded context is a part of the domain with its own model and language, the natural unit for a
   service or team. An aggregate is a cluster of objects inside a context kept consistent in one
   transaction; invariants inside it are immediate, across aggregates eventual.

   </details>
4. Conway's law and the inverse Conway maneuver?
   <details><summary>Answer</summary>

   Systems copy the communication structure of the organization that builds them (Conway, 1968). The
   inverse maneuver shapes teams to match the desired architecture, e.g. one stream-aligned team per
   bounded context.

   </details>
5. When synchronous calls, when events?
   <details><summary>Answer</summary>

   Sync for queries and commands whose result the user needs now; events for work after the response
   and for propagating state. Sync couples availability and latency; events decouple them at the cost
   of eventual consistency and a flow that is harder to see.

   </details>
6. API gateway vs BFF vs service mesh?
   <details><summary>Answer</summary>

   Gateway: the external entry point for TLS, auth, rate limits, routing. BFF: a per-client API owned
   by that client's team, aggregating backend calls. Mesh: sidecar proxies handling service-to-service
   mTLS, retries, timeouts and telemetry, configured by a control plane.

   </details>
7. Fowler's three kinds of event-driven architecture?
   <details><summary>Answer</summary>

   Event notification (small event, consumers may call back), event-carried state transfer (event
   carries the state; consumers keep local copies), event sourcing (events are the source of truth).

   </details>
8. How does an event store prevent lost updates?
   <details><summary>Answer</summary>

   Append is a compare-and-set on the stream version; a stale writer gets a conflict, reloads,
   re-decides and appends again. In `event_sourcing.py`: 300 races, 0 overdrafts with the check, 300
   without.

   </details>
9. What is CQRS and what problem does it introduce?
   <details><summary>Answer</summary>

   Separate write models (aggregates) from read models (projections per query, built from events).
   Read models lag, so authors may not see their writes: return state from the command, wait for the
   projection checkpoint to pass the write's position, or read the write model.

   </details>
10. How do snapshots change replay cost; how do you pick the interval?
    <details><summary>Answer</summary>

    A load costs $k$ applies without snapshots, about $N/2$ with one every $N$ events. Work per event
    $r N/2 + C/N$ is minimized at $N^* = \sqrt{2C/r}$ (10 for $C = 50$, $r = 1$). Short streams need none.

    </details>
11. How do you evolve event schemas in an immutable log?
    <details><summary>Answer</summary>

    Add only optional fields, never change a field's meaning (new event type instead), upcast old
    versions on read with pure per-event functions, copy-transform the store for big changes, and
    version published events like an API.

    </details>
12. How do you erase a user's personal data in an event-sourced system?
    <details><summary>Answer</summary>

    Keep PII out of events (references to a deletable store) or crypto-shred: per-subject keys, delete
    the key. Projections must drop decrypted copies, and key backups need the same retention rule.

    </details>
13. Why not two-phase commit across microservices?
    <details><summary>Answer</summary>

    Every participant must support prepare/commit, locks are held across round trips, it blocks if the
    coordinator dies after prepare, and third parties (card processors) don't offer it. Sagas trade
    isolation for availability and autonomy.

    </details>
14. Compensatable, pivot, retriable: where does the payment go?
    <details><summary>Answer</summary>

    Compensatable steps can be semantically undone; the pivot is the go/no-go point; retriable steps
    follow it and must eventually succeed. The charge is usually the pivot, with reversible holds before
    it so confirmations after it can't fail for business reasons.

    </details>
15. Choreography or orchestration for a five-step order flow?
    <details><summary>Answer</summary>

    Orchestration: an explicit flow with timeouts, compensations, visibility and an owner. Choreography
    suits 2–3 stable steps; beyond that the implicit flow is hard to change and debug.

    </details>
16. The orchestrator crashes right after sending "charge card". What happens?
    <details><summary>Answer</summary>

    A new orchestrator rebuilds state from the log, sees `step_started` without `step_done`, and
    re-sends the charge with the same idempotency key: the payment service returns the stored result
    or executes it now. Exactly one charge. The check crashes after each of 23 log positions.

    </details>
17. Reserving a room times out three times. Compensate?
    <details><summary>Answer</summary>

    Yes: the outcome is unknown, so cancel with the same key. Cancel is idempotent and leaves a
    tombstone if the reservation never arrived, so a late reserve is refused. A definitive "sold out"
    needs no compensation.

    </details>
18. What is a semantic lock and what must come with it?
    <details><summary>Answer</summary>

    A visible "pending" marker from a compensatable step (a hold). It needs a TTL or reconciliation
    job so a lost saga can't lock inventory forever, and a policy for readers (wait, fail, or treat as
    taken).

    </details>
19. What does a durable execution engine do, and what does it require?
    <details><summary>Answer</summary>

    It records activity results and timers in an event history and, after a crash, replays the
    workflow code against it. Workflow code must be deterministic (no direct clocks, randomness or
    I/O) and versioned when it changes under running instances.

    </details>
20. Why is a dual write to a database and a broker wrong?
    <details><summary>Answer</summary>

    A failure between the writes leaves them inconsistent with no record. Use a transactional outbox
    or CDC. In `migration.py`, dual writes with 1% failures lose 27 writes and leave 9 keys divergent.

    </details>
21. Migrate a 2 TB table to a new database with no downtime.
    <details><summary>Answer</summary>

    Snapshot at LSN $s$; tail CDC from $s$; backfill with version-conditional writes and tombstones;
    catch up; verify with range hashes and repair; shadow reads with lag-aware comparison; cut over
    with a brief freeze and drained lag; reverse CDC for a rollback window; contract. Throttle the
    backfill and go tenant by tenant or cell by cell when possible.

    </details>
22. Waves of 1/2/4/6/7 of 20 cells, 60 minutes apart, mean time-to-detect 30 minutes: expected
    tenants hit by a bad deploy?
    <details><summary>Answer</summary>

    $\sum_i w_i e^{-a_i/D} = 0.05 + 0.1e^{-2} + 0.2e^{-4} + 0.3e^{-6} + 0.35e^{-8} \approx 6.8\%$, vs
    100% all at once. With a 240-minute mean time-to-detect it is about 52%: detection matters most.

    </details>
23. Shuffle sharding, 100 workers, 5 per tenant: who does a poison tenant take down?
    <details><summary>Answer</summary>

    Fully down: $1/\binom{100}{5} \approx 1.3 \times 10^{-8}$ of tenants. About 23% share at least one
    worker and survive if clients retry on their other workers.

    </details>
24. Active-active with LWW: how many writes do you lose on a hot key?
    <details><summary>Answer</summary>

    At rate $\lambda$ per region and delay $d$: $2\lambda^2 d$ concurrent pairs per second and
    $2\lambda(1 - e^{-\lambda d})$ lost writes per second; about 2,600 an hour at 2 writes/s and
    100 ms. Use single-home per key, CRDTs or synchronous writes where losses are unacceptable.

    </details>
25. (Principal) The CTO wants to "move to microservices" next year for a 150-engineer monolith.
    <details><summary>Answer</summary>

    Measure what hurts first (deploy lead time, change failure rate, cross-team incidents, scaling hot
    spots). Usually step one is a modular monolith with enforced boundaries and owned tables. Then
    extract only modules with a named force, each via a strangler-fig route, CDC data migration and a
    rollback plan; budget platform work, on-call and the cost premium; define success metrics upfront.

    </details>

## 19. Exercises

1. **Break it (event store).** In `EventStore.append`, delete the `expected_version != current`
   comparison. Predict which checks fail (the stale-append check and the optimistic-concurrency check:
   races now overdraw, like the negative control) and run `architecture_check.py`.
2. **Break it (saga).** In `Orchestrator.resume`, compensate only steps in `s.done` instead of
   `s.started`. Predict which invariant breaks under lost responses (a reservation that executed but
   timed out is never cancelled: a leaked hold) and confirm with the saga checks.
3. **Break it (migration).** In `run_cdc`, make the backfill write blindly (`new.put` instead of
   `new.put_if_newer`). Predict whether any check fails. (None does: `verify_and_repair` silently
   repairs the stale keys, 91 of them for seed 5; print `r.repaired`.) Then also disable the
   `verify_and_repair` call and watch four migration checks fail. A non-zero repair count is a bug
   report, not a success.
4. **Choreography.** Implement the booking saga as choreography: each service subscribes to the
   previous event and emits the next; compensation is triggered by failure events. Reuse
   `check_invariants` and count how many places know the full flow.
5. **Hold TTLs.** Give holds an expiry and add a reconciliation sweep that cancels expired holds of
   non-terminal sagas. Make the "no durable log" variant pass the invariant check *eventually* and
   measure seat-minutes wasted as a function of the TTL.
6. **Projection lag and read-your-writes.** Make projections asynchronous (process N events per tick)
   and add a `wait_for(position)` API. Add a check that a client that waits for its write's position
   always reads its own write.
7. **Per-tenant migration.** Extend `CellRouter.move` to drive `migration.run_cdc` for one tenant's
   keys and flip the pointer only after verification; check no write is lost while 20 tenants move.
8. **Cost lever.** Add a CDN with hit ratio $h$ to `monthly_bill` (egress cost x $(1-h)$ plus a CDN
   price per GB) and same-AZ routing for internal calls. Find the hit ratio at which the microservices
   bill drops below today's monolith bill.
9. **Design: payment ledger.** Write a one-page design (template in [`../principal/`](../principal/))
   for a ledger service with event sourcing, double-entry invariants inside one aggregate, a refund
   saga with a payment provider that has no idempotency keys of its own, and a migration from a
   mutable `balances` table. Compare with [`../interviews/17-payment-system.md`](../interviews/17-payment-system.md).
10. **Design: cells for a CI platform.** Design the cell layout of a GitHub-Actions-like platform
    ([`../interviews/28-ci-cd-platform.md`](../interviews/28-ci-cd-platform.md)): what is in a cell,
    what is global, how a tenant is placed and moved, and the expected blast radius of a bad runner
    image rolled out in waves.

## 20. Resources

- Garcia-Molina and Salem, *Sagas*, SIGMOD 1987.
- Pat Helland, *Life beyond Distributed Transactions: an Apostate's Opinion*, CIDR 2007.
- Melvin Conway, *How Do Committees Invent?*, Datamation, 1968.
- Eric Evans, *Domain-Driven Design*, Addison-Wesley, 2003.
- Chris Richardson, *Microservices Patterns*, Manning, 2018 (sagas, countermeasures, outbox).
- Sam Newman, *Building Microservices* (2nd ed., 2021) and *Monolith to Microservices* (2019), O'Reilly.
- Martin Kleppmann, *Designing Data-Intensive Applications*, O'Reilly, 2017 (chapters 9, 11, 12).
- Matthew Skelton and Manuel Pais, *Team Topologies*, IT Revolution, 2019.
- James Lewis and Martin Fowler, *Microservices*, martinfowler.com, 2014; Martin Fowler, *What do you
  mean by "Event-Driven"?*, 2017; *StranglerFigApplication*; *ParallelChange*.
- Michael Nygard, *Documenting Architecture Decisions*, 2011.
- Colm MacCárthaigh, *Workload isolation using shuffle-sharding*, Amazon Builders' Library:
  https://aws.amazon.com/builders-library/workload-isolation-using-shuffle-sharding/
- AWS, *Reducing the Scope of Impact with Cell-Based Architecture*, AWS Well-Architected, 2023.
- Uber Engineering, *Introducing Domain-Oriented Microservice Architecture*, 2020.
- Jacqueline Xu, *Online migrations at scale*, Stripe, 2017.
- Temporal documentation (workflows, activities, determinism): https://docs.temporal.io/
