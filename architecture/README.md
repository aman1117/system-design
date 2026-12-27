# Architecture: services, events, sagas, cells and migrations, built and measured

Here the building blocks of the earlier modules become systems. You build from scratch the
patterns that decide how a system is cut into pieces and how the pieces stay correct together: an
event store with optimistic concurrency, projections, snapshots, upcasting and crypto-shredding; an
orchestrated saga that survives lost messages and its own crashes; an online migration that shows why
dual writes lose data and change data capture (CDC) doesn't; a cell router with blast-radius math and
shuffle sharding; a feature-flag evaluator with consistent bucketing, monotone staged rollouts, kill
switches and last-known-good config; the availability, latency and dollar cost of a service boundary;
and the arithmetic of multi-region writes. No Temporal, no Kafka, no Kubernetes, no LaunchDarkly: you
see every line, and `architecture_check.cpp` checks every claim.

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
> [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md),
> [`../interviews/36-feature-flags.md`](../interviews/36-feature-flags.md) (section 13 at fleet
> scale), and the strategy in [`../principal/`](../principal/).

<!-- maths -->
> **Maths for this module:** [Series and parallel](https://github.com/aman1117/math/blob/main/reliability/README.md#series-and-parallel) (call chains) · [At least one](https://github.com/aman1117/math/blob/main/probability/README.md#at-least-one) (fan-out) · [State machines](https://github.com/aman1117/math/blob/main/graphs/README.md#state-machines) (sagas) · [Commutative, associative, idempotent](https://github.com/aman1117/math/blob/main/sets_orders/README.md#commutative-associative-idempotent) (retries of a step) · [Counting links and pairs](https://github.com/aman1117/math/blob/main/counting/README.md#counting-links-and-pairs) (services and teams) · [Errors, power and sample size](https://github.com/aman1117/math/blob/main/inference/README.md#errors-power-and-sample-size) (canaries) · [Rates: amount, time and rate](https://github.com/aman1117/math/blob/main/units/README.md#rates-amount-time-and-rate) (sizing). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#architecture).
<!-- /maths -->

## Files

Each header (`saga.hpp`) holds the code; the program next to it (`saga.cpp`) runs that code and prints
the numbers quoted below.

| File | What it teaches |
|------|-----------------|
| `event_sourcing.hpp`, `event_sourcing.cpp` | `EventStore` (streams, global positions, `append(..., expected_version)` as compare-and-set); the `BankAccount` aggregate; `Repository` (snapshot + tail replay, counts `events_applied`); `execute` (load, decide, append, retry on conflict); `BalanceProjection` / `OwnerDirectory` read models with checkpoints; `upcast`; `KeyVault` crypto-shredding; `concurrent_withdrawals`; `replay_cost`. |
| `saga.hpp`, `saga.cpp` | Trip-booking saga: services with idempotency tables, holds and tombstones; a `Network` that loses requests or responses; `CrashInjector`; `SagaLog`; `Orchestrator` (compensatable steps, pivot, retriable steps, `rebuild` + `resume`); `check_invariants`; `simulate` with negative controls. |
| `migration.hpp`, `migration.cpp` | Online migration while the app writes: `run_naive` (dual write + blind backfill) vs `run_cdc` (snapshot at an LSN, versioned backfill, CDC tail, `verify_and_repair`, freeze + cutover, reverse CDC); lag-aware shadow reads. |
| `cells.hpp`, `cells.cpp` | `CellRouter`; rollout `Plan`s in waves (`WAVES` by cell, `HOST_WAVES` by host); `expected_blast` (closed form) vs `simulate_rollouts`; shared fleet vs cells; shuffle sharding by enumeration vs $1/\binom{n}{k}$. |
| `feature_flags.hpp`, `feature_flags.cpp` | `bucket(salt, unit_id)` (SHA-256 → [0, 1)); `Flag`, `Rule`, `evaluate` (kill switch > targeting rules > percentage rollout); `validate`/`parse` (config as code); `ConfigServer`, `FlagClient` (validate, last-known-good on disk) vs `NaiveClient`; `run_fleet` (bad push, outage, restart, kill switch); `propagation_delays` (poll vs push); chi-square and cohort-overlap helpers. |
| `service_graph.hpp`, `service_graph.cpp` | Call-tree availability (closed form vs brute force over $2^n$ states); in-process vs remote-hop latency; fan-out tail; `monthly_bill` for a modular monolith vs 12 microservices (at 35% and at equal 50% utilization). |
| `regions.hpp`, `regions.cpp` | Failover loss = rate x mean lag; active-active LWW conflicts ($2\lambda^2 d$) vs simulation; write latency per strategy. |
| `architecture_check.cpp` | 39 checks in about 2 s against brute force, closed forms or invariants, with negative controls. |
| `saga_visual.cpp` | Terminal walkthrough: a saga compensating after a lost response and a refused payment, then one committing through an orchestrator crash after the pivot. |
| `make_figures.cpp` → `images/` | Draws the 8 figures from the module's own simulations (~3 s). |

### Suggested order

Run every command from the repository root. `./run` compiles a program before its first run, which
takes a few seconds; after that, each one finishes in about 2 seconds or less.

1. Read sections 1–3; run `./run architecture/service_graph` and compare with section 1.
2. Read sections 4–5; run `./run architecture/event_sourcing`, then read `event_sourcing.hpp` top to
   bottom (`EventStore::append`, `BankAccount`, `Repository`, `execute`).
3. Read section 6; run `./run architecture/saga_visual` (Enter at each step), then
   `./run architecture/saga` to watch the broken variants leak money and seats.
4. Read sections 7–9 (workflow engines, data patterns, multi-tenancy).
5. Read section 10; run `./run architecture/cells`.
6. Read section 11; run `./run architecture/regions`.
7. Read section 12; run `./run architecture/migration`: naive ends divergent, CDC at zero.
8. Read section 13; run `./run architecture/feature_flags`: a monotone rollout, two flags with and
   without a salt, and a naive client failing through a bad config push.
9. Run `./run architecture/architecture_check`: every claim so far.
10. Read sections 14–17 (cost, ADRs, case studies, principal lens).
11. Answer the interview questions out loud, then do the exercises.

Redraw the pictures with `./run architecture/make_figures`.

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
| **Modular monolith** | One deployable, but code split into modules with *enforced* interfaces and data ownership (each module owns its tables) | Most benefits of boundaries (ownership, encapsulation) at in-process cost; easy to extract a module later | Still one deploy and one runtime; enforcement needs tooling (Shopify's Packwerk, section 16) | Default for most companies, including large ones |
| **Microservices** | Many independently deployable services, each owning its data, talking over the network | Independent deploys, scaling, tech choices and failure isolation; team autonomy at hundreds of engineers | Network latency and partial failure; no cross-service transactions (section 6); distributed debugging; per-service operational floor | Many teams that must ship independently; parts with very different scaling or reliability needs |

**Availability multiplies.** A request succeeds only if every service on its *required* path is up.
Of 1,000 requests, 999 get through the first service (99.9% available); 99.9% of those get through the
second, and so on. If the services fail independently, each one multiplies the share of requests that
survive by its own availability, so $n$ services at availability $a$ give $a^n$ ($\prod$ means
"multiply them all"):

```math
A_{\text{request}} = \prod_{i \in \text{required}} a_i \qquad 0.999^{10} = 0.990045 \;\Rightarrow\; 5{,}232 \text{ minutes down per year instead of } 526
```

`service_graph.hpp` checks this against brute force. The checkout call tree in `example_tree` has 6
required services (gateway, auth, cart, pricing, tax, payments) and 4 *optional* ones
(recommendations, reviews, ads, loyalty) that have a fallback:

```cpp
/// P(the request succeeds): the node itself and every required subtree must be up.
inline double tree_availability(const Node& node) {
    double below = 1;
    for (const Node& c : node.required) below *= tree_availability(c);
    return node.availability * below;
}
```

Enumerating all $2^{10}$ up/down states gives the same 0.994015 as the closed form. Were the 4
optional services required, it would drop to 0.990045: **graceful degradation is worth as much
availability as removing four services.** Every dependency is either on the critical path (and must
be far more available than your SLO) or has a fallback (cached value, default, hide the widget).

**Latency adds, and the tail compounds.** `chain_latency` runs the same work in one process or with a
remote hop between steps. Most steps take about 2 ms and a few take several times longer (a *lognormal*
distribution with median 2 ms). A remote hop adds a median 0.6 ms of serialization, network and sidecar
proxies, plus a 0.2% chance of a 50 ms slow hop: a GC pause, a retransmission. In the table, p50 is the
median (half of the requests are faster) and p99 is the time that 99% of the requests stay under.
20,000 requests each:

| Sequential hops | Monolith p50 / p99 | Microservices p50 / p99 |
|---|---|---|
| 0 | 2.0 / 6.3 ms | 2.0 / 6.3 ms |
| 2 | 6.5 / 13.2 ms | 7.8 / 15.1 ms |
| 5 | 13.3 / 22.2 ms | 16.6 / **61.5** ms |
| 10 | 24.6 / 35.9 ms | 31.1 / **80.8** ms |

The median barely notices the hops (+0.6 ms each). The p99 jumps from 24.7 ms at 4 hops to 61.5 ms at
5. Why there? Sort 1,000 requests by latency: the p99 is the 990th, and the requests that hit a slow hop
sit at the very end. If fewer than 10 hit one, the 990th is a normal request; if more than 10 did, it is
a slow one. A request escapes every slow hop with probability $0.998^5$, so at 5 hops the share that
hits at least one is $1 - 0.998^5 = 0.00996$, about 10 in 1,000: from there on the slow hop *is* the p99.
That is the fan-out law of [`../estimation/`](../estimation/) applied to depth, and it is why deep
synchronous call chains are a smell.

![Availability and latency of a call path](images/composition.svg)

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
  `event_sourcing.hpp` is one: "balance never negative" is enforced inside `withdraw`, and the stream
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
  1), CPU per pod (the "RPC + sidecars" bar of section 14) and a control plane that can itself fail.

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
(`event_sourcing.hpp`):

```cpp
int append(const std::string& stream, const std::vector<NewEvent>& events, std::optional<int> expected_version,
           int schema = 2) {
    int current = version(stream);
    if (expected_version && *expected_version != current)
        throw ConcurrencyError(f("{}: expected v{}, store has v{}", stream, *expected_version, current));
    // ... write the events as versions current + 1, current + 2, ..., then notify the subscribers
}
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

**Snapshots.** Loading a stream of $k$ events costs $k$ applies. While a stream grows from 1 to $n$
events, the average load costs $(1 + 2 + \dots + n)/n = (n+1)/2$ applies: 2,500.5 for 5,000 events. A
snapshot every $N$ events leaves only the events after the last one to replay, $k \bmod N$ (the
remainder of $k$ divided by $N$). The remainders 0, 1, ..., $N-1$ come round equally often, so the
average is $(N-1)/2$: 4.5 for $N = 10$, 24.5 for $N = 50$, 99.5 for $N = 200$, exactly what
`Repository::load` measures.

How often should you take one? Each snapshot is itself a write, with cost $C$ (counted in event
applies), and the stream is loaded $r$ times for every event appended to it. With $C = 50$ and $r = 1$,
the work per appended event is:

| Snapshot every $N$ events | Replay, about $rN/2$ | Snapshot writes, $C/N$ | Total |
|---|---|---|---|
| 5 | 2.5 | 10 | 12.5 |
| **10** | 5 | 5 | **10** |
| 20 | 10 | 2.5 | 12.5 |

A larger $N$ makes the first cost grow and the second shrink, and the sum is smallest where the two are
equal, $rN/2 = C/N$. Solving for $N$ gives the best interval $N^{\ast}$:

```math
\text{work per event} \approx r \cdot \frac{N}{2} + \frac{C}{N} \quad\Rightarrow\quad N^* = \sqrt{\frac{2C}{r}} \qquad (C = 50,\; r = 1 \Rightarrow N^* = 10)
```

![Replay cost vs snapshot interval](images/replay_snapshot.svg)

**What to look at:** left, replay cost per load is a line of slope 1 in log-log space ($\approx N/2$),
the dots measured by `Repository::load` sit exactly on the closed form, and the red dotted line is the
no-snapshot cost of a 5,000-event stream (2,500 applies). Right, total work per appended event is
smallest at the stars, $N^{\ast} = \sqrt{2C/r}$: about 32 for 0.1 loads per event, 10 for 1, about 3 for
10. The curves are flat near the star, so a round number close to it is fine. Most streams are short
(an order has tens of events) and need no snapshots at all: add them when you measure slow loads.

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

**Three ingredients make it correct.** `saga.hpp` attacks an orchestrator with lost requests (nothing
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

```cpp
try {
    call(step, step.op, saga, s.trip, step.retry_forever);
} catch (const StepFailed& e) {  // refused (BusinessError) or timed out too often (GiveUp)
    // A refusal is definitive: thanks to the idempotency key, nothing happened.
    // Giving up after timeouts is not: the step may have executed.
    const LogRecord why{.saga = saga, .type = "step_failed", .step = i, .reason = e.what(), .definitive = e.definitive};
    log_.append(crash_, why);
    // ... log "compensating", then undo every step that was started and not refused
}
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

That is part 1 of `saga_visual.cpp`. Over 1,000 random sagas in the check (10% lost requests, 10%
lost responses, 354 orchestrator crashes), 688 commit, 312 compensate and **0** violate the
invariants: a committed trip has exactly one confirmed seat, one confirmed room and one charge; a
compensated trip has none; customers' plus merchant's money is conserved; no seat is held by nobody.

![Saga outcomes vs fault rate](images/saga_outcomes.svg)

**What to look at:** left, with all three ingredients the committed/compensated split (about 60/40,
from sold-out flights and insufficient funds) barely moves as timeouts go from 0% to 30%; only the
work grows, from 4.92 to 6.59 network calls per saga. Right, remove one ingredient and money or
seats leak: without idempotency keys, retried reserves and charges execute twice (6% of sagas
violate the invariant at 5% timeouts, 35% at 30%); without a durable log, a 2% crash chance per log
write abandons 62 of 300 sagas and leaves 16% with a seat or room held forever. (Why so many? A saga
writes about 11.5 records, so it meets at least one crash with probability $1 - 0.98^{11.5} = 0.21$.)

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
transition (on the order of \$25 per million at list price). Section 14 does the arithmetic: 10
transitions per request at 100 req/s is about \$64,800 a month, the root of the Prime Video case
(section 16). **When not to use one:** millisecond request paths (each step adds a persistence round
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

`CellRouter` in `cells.hpp` is one table plus a placement rule (least-loaded cell with room; "all
cells full" means add a cell). Placing 1,000 tenants, 2% of them ten times bigger, into 20 cells of
80 units gives loads between 57 and 67. The router is touched by every request, so it must be the
simplest, most available thing in the system: a small replicated table cached at the edge, changing
only when a tenant moves (section 12's recipe, for one tenant's data).

**Deploying in waves.** Roll out to 1 canary cell, then 2, 4, 6 and 7 of 20, 60 minutes apart. How many
tenants does a bad change reach? That depends on how fast you notice it. Suppose the detection time $X$
after the first wave is random with mean $D = 30$ minutes, *exponentially* distributed: the chance that
nobody has noticed after $a$ minutes is $e^{-a/D}$, with $e \approx 2.718$. Then:

- The canary cell (5% of tenants) always gets the bad change. The second wave (10%) starts at minute 60
  and gets it only if nobody has noticed by then: probability $e^{-60/30} = e^{-2} = 0.135$. On average
  it adds $0.10 \times 0.135 = 0.0135$, or 1.35% of tenants. The later waves add even less.
- An exponential time has no memory: if the bug is still unnoticed at minute $a$, detection takes
  another $D$ minutes on average, whatever $a$ is. After that the rollback takes $R$ minutes. So a wave
  that is reached at all shows errors for $D + R$ minutes on average.

In general wave $i$ starts at minute $a_i$ and holds the share $w_i$ of the tenants. With
$\mathbb{E}[\cdot]$ for "the average of" and $\sum_i$ for "add up over all waves":

```math
\mathbb{E}[\text{tenants affected}] = \sum_i w_i\, e^{-a_i/D} \qquad
\mathbb{E}[\text{tenant-minutes}] = \sum_i w_i\, e^{-a_i/D}\,(D + R)
```

With $D = 30$ and $R = 15$, the first sum is
$0.05 + 0.1e^{-2} + 0.2e^{-4} + 0.3e^{-6} + 0.35e^{-8} = 0.068$ (the five terms: 0.0500, 0.0135, 0.0037,
0.0007, 0.0001). So 6.8% of tenants and 3.1 minutes of errors per tenant, versus 100% and 45 for an
all-at-once deploy. 20,000 simulated incidents give the same numbers (the check allows 2% error and
measures 0.30%).

![Blast radius](images/blast_radius.svg)

**What to look at:** left, one incident detected at minute 100. All-at-once and waves on a shared
fleet both put *every* tenant in front of errors (each tenant's requests are spread over all hosts,
so 5% bad hosts means about 5% errors for everyone); with cells only the 3 exposed cells' tenants
(15%) see errors. The share of failing *requests* is the green line in both cases: cells don't
reduce a deploy's error-minutes, they concentrate them on fewer customers, which is what makes a
poison tenant survivable. Middle, the *expected* exposure, closed form (lines) vs simulation (dots).
Its y axis is a share of whatever the plan rolls out to: for cells (green) the share of cells *is*
the share of tenants, 6.8% at a 30-minute mean time-to-detect; for a shared fleet rolled out by
hosts (blue, `HOST_WAVES`, waves of 1/4/15/80% of hosts) it is the share of hosts, i.e. of
*requests*, 2.0% at 30 minutes, while the share of tenants touched stays 100% as on the left. Both
curves show the same law: waves only help while detection beats the bake time; at a mean
time-to-detect of 240 minutes, 52% of cells (51% of hosts) are exposed anyway. **Invest in detection
before adding waves.** Right, poison-tenant blast radius: everyone, one in 20, or
$1.3 \times 10^{-8}$.

**Shuffle sharding** (Amazon Builders' Library). Within a cell, tenants share fate. Instead give each
tenant a random $k$ of $n$ workers, its *shard*. A poison tenant kills its $k$ workers; another tenant
is fully down only if its $k$ workers are exactly those, and hit (at least degraded) if it shares one
or more of them.

Count the shards for $n = 4$ workers and $k = 2$. There are 6: {1,2}, {1,3}, {1,4}, {2,3}, {2,4} and
{3,4}. If the poison tenant has {1,2}, one shard of the six is fully down ({1,2} itself), four share one
worker, and one is untouched ({3,4}). In general $\binom{n}{k}$ ("n choose k") is the number of
different sets of $k$ workers out of $n$, here $\binom{4}{2} = 6$, and the untouched shards are those
chosen entirely from the $n - k$ healthy workers:

```math
P(\text{fully down}) = 1 \Big/ \binom{n}{k} \qquad P(\text{hit}) = 1 - \binom{n-k}{k} \Big/ \binom{n}{k} \qquad n = 100, k = 5:\ \frac{1}{75{,}287{,}520} \approx 1.3 \times 10^{-8}
```

For $n = 8$ and $k = 2$: 28 shards, 1/28 fully down, 13/28 hit (the fully-down one included). The check
enumerates every shard for (8,2), (10,3) and (12,4) and matches both formulas exactly; with 20,000
random tenants on (100,5), 4,595 share a worker with the poison tenant (4,608 expected) and none lose
all five. Degraded tenants survive if clients retry another of their workers
([`../networking/`](../networking/)).

**Costs, and when not to.** Each cell carries fixed overhead (databases, caches, monitoring);
cross-cell features (global search, global uniqueness) need a global service that reintroduces shared
fate; rebalancing tenants is a data migration. Use cells when "all customers down" is an existential
event: large multi-tenant control planes, payments, identity.

## 11. Multi-region: active-passive, active-active and data residency

**The problem.** Regions fail, distant users pay 100–200 ms round trips, and some laws keep data in a
country. Several regions fix this and create the hardest consistency problem in the course: two
copies, a speed-of-light delay, and writes on both sides. Two numbers frame it: **RTO** (time to
recover) and **RPO** (recent data you may lose).

**Active-passive.** One region takes writes and replicates them asynchronously. The writes still in
flight when the active region dies are lost. How many is that? At 1,000 writes/s, each in flight for
0.5 s on average, about 1,000 × 0.5 = 500 writes are in flight at any moment: arrivals per second times
the time each one stays (Little's law, [`../estimation/`](../estimation/)). For $\lambda$ writes per
second and a mean delay $L$:

```math
\mathbb{E}[\text{writes lost}] = \lambda \int_0^\infty P(\text{delay} > s)\, ds = \lambda L
```

The middle term is the proof that this holds for *any* delay distribution. A write made $s$ seconds
before the crash is lost only if its delay is longer than $s$; adding that up over all past moments
gives the mean delay.

`regions.hpp` measures 49.8 at 100 writes/s with $L = 0.5$ s (formula 50) and 499.8 at 1,000 writes/s
(500). Even at 10 writes/s and 0.1 s, where only one write is in flight on average, a failover usually
loses something. A count of many independent, individually unlikely events with mean $m$ is 0 with
probability $e^{-m}$ (a *Poisson* count), here $e^{-1} = 0.37$, so 63% of failovers lose at least one
write (measured: 65%; the gap is noise from 400 trials). RPO = 0 needs synchronous replication (a
cross-region RTT on every write) or cross-region consensus ([`../consensus/`](../consensus/)).

**Active-active.** Both regions accept writes, and each write takes $d$ seconds to reach the other
region. Two writes, one in region A at time $t_a$ and one in region B at $t_b$, are concurrent if
$\lvert t_a - t_b \rvert < d$: neither had seen the other. Say the regions write one key at random
moments, $\lambda_A$ and $\lambda_B$ times per second on average. Each A write meets every B write made
in the $d$ seconds before it and in the $d$ seconds after it, on average $2d\lambda_B$ of them; that is
where the factor 2 comes from. Under last-writer-wins (LWW), an A write is silently overwritten if at
least one B write lands in the $d$ seconds after it: probability $1 - e^{-\lambda_B d}$.

```math
\text{concurrent pairs/s} = 2\,\lambda_A \lambda_B\, d \qquad
\text{lost under LWW/s} = \lambda_A (1 - e^{-\lambda_B d}) + \lambda_B (1 - e^{-\lambda_A d})
```

Ten simulated hours at 0.5 writes/s per region: 3,609 pairs at 200 ms (formula 3,600) and 3,447 lost
writes (3,425.9); at 1 s, 17,991 pairs (18,000) and 14,233 lost (14,164.9).

![Multi-region conflicts and failover loss](images/multi_region.svg)

**What to look at:** left, lost writes per hour on one key grow linearly with the delay and
quadratically with the write rate, as long as $\lambda d$ is small, because then
$1 - e^{-\lambda d} \approx \lambda d$. At 2 writes/s per region and 100 ms, about 2,600 writes an hour
are silently discarded by last-writer-wins; at 0.1 writes/s, 7. The red curve bends at the top right:
at 2 writes/s and 1 s, 12,451 writes an hour are lost, not the 28,800 of the straight-line rule,
because a write cannot be lost twice. Hot keys conflict, cold keys almost never. Right, failover loses
rate $\times$ lag on average: 1,000 writes/s with 1 s of lag is 1,000 writes gone, a number to write
next to "async replication" in the design doc.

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

**Moving live data.** `migration.hpp`: 2,000 keys, 20 writes per tick (10% deletes), migration from
tick 10, cutover at tick 90, 1% of writes to the new store fail. The hottest 20% of keys get 84% of the
writes: 80% are aimed at a hot key, and the other 20% pick any key, so a fifth of those hit a hot one
too ($0.8 + 0.2 \times 0.2 = 0.84$).

*Naive: dual write + blind backfill.* The app writes old then new (a failed second write is logged
and dropped); a job copies batches old to new. The simulator counts three bugs: **27 lost writes**
(the dual write failed; nothing repairs them); **22 stale overwrites** (the backfill reads `v1`, the
app writes `v2` to both, the backfill writes `v1` over `v2`); and **5 resurrected deletes** (the same
race where `v2` is a delete). After cutover 9 keys still differ, and every seed in the check diverges.

*CDC + versioned backfill + verify.* The app writes **only the old store**. The migration takes a
consistent snapshot at log position (LSN) $s$, tails the change log from $s$, copies the snapshot in
batches, and makes every write into the new store conditional on the version:

```cpp
bool put_if_newer(int key, const Entry& e) {  // an Entry is a value (none = deleted) and its version
    const auto cur = data.find(key);
    if (cur != data.end() && cur->second.version >= e.version) return false;
    put(key, e);
    return true;
}
```

so backfill and CDC may arrive in any order, any number of times; deletes are versioned tombstones
and can't be resurrected; a failed apply is retried, turning failures into **lag**, never divergence.
Then **verify** (range hashes, then keys in mismatching ranges, repair from the source of truth),
**cut over** (freeze writes for one tick, drain the lag to 0, switch), and keep **reverse CDC** new to
old for the rollback window. The CDC consumer is also taken down for ticks 65–72. The backlog grows by
20 changes per tick, to 160 at tick 72. Only 139 keys diverge then, because hot keys repeat: 160 writes
are expected to touch 139.6 different keys. Once back, the consumer applies up to 40 changes per tick
while 20 new ones arrive, so the backlog shrinks by about 20 per tick: 160 changes need 8 ticks, 9 here
because retries use up a few slots, and divergence is back to 0 at tick 81 with no repair. Final
divergence is 0 on every seed, also with 5% apply failures, and the old store stays identical after
cutover.

![Migration divergence over time](images/migration.svg)

**What to look at:** left (log scale, divergent keys + 1), both strategies start with all 2,000 keys
missing and converge during the backfill. When it ends at tick 59, CDC drops to 0 while naive drops to
15 and then wanders between 7 and 14 for good: each lost write or stale overwrite is permanent until that
key is written again. Right (linear, after the backfill), the CDC divergence spike during the consumer
outage follows the backlog (dashed) and heals itself; it stays a little lower because several changes to
one hot key make only one divergent key. *Lag is a delay; dual-write loss is corruption.*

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

## 13. Feature flags and dynamic configuration: release without a deploy

**The problem.** A deploy puts new code on every host, and undoing it is another deploy: tens of
minutes during which the bug is live, with release timing chained to the deploy train. You want to
ship the new checkout *dark*, turn it on for employees, then 1%, 5%, 20%, 100% of users, and turn it
off in seconds when a metric moves. That is a **feature flag**: a branch in the code whose condition
is read at runtime from dynamic configuration. It separates *deploy* (code on hosts) from *release*
(who gets the behaviour), and in doing so it makes the config system the fastest, widest change path
in the company. Some of the largest recent outages were config pushes, not code (section 16).

Flags come in four kinds with different lifetimes (Pete Hodgson's taxonomy, martinfowler.com, 2017):
**release** toggles (hide unfinished code; delete within weeks), **experiment** toggles (A/B tests,
per user), **ops** toggles or **kill switches** (shed or disable a feature under load or failure;
long-lived, and dead unless exercised) and **permission** toggles (per plan or tenant).

**Evaluation** (`feature_flags.hpp`) is a pure function of the flag and a request context, run
in-process by an SDK: kill switch first, then targeting rules in order (deny list, internal users,
a country, a minimum app version; first match wins), then the percentage rollout.

```cpp
inline Decision evaluate(const Flag& flag, const Json& ctx, BucketFn bucket_fn = bucket) {
    if (flag.killed) return {false, "kill switch"};
    for (std::size_t i = 0; i < flag.rules.size(); ++i)
        if (flag.rules[i].matches(ctx)) return {flag.rules[i].serve, f("rule {}", i)};
    const Json unit = ctx.get(flag.unit);
    if (unit.is_null()) return {false, "no unit id"};
    const std::string id = unit.is_string() ? unit.str() : unit.dump();
    return {bucket_fn(flag.salt, id) < flag.percent.value() / 100, "rollout"};
}
```

**Consistent bucketing.** `bucket(salt, unit_id)` hashes `"salt.unit_id"` with SHA-256 and maps the
top 53 bits to a number from 0 up to, but not including, 1. Why 53 and not 64? A `double` stores 53
significant binary digits. The largest 64-bit hash would become 0.111…1 with 64 ones; that needs 64
digits, so it rounds up to exactly 1.0, a bucket no rollout below 100% could reach.

The bucket must be **deterministic everywhere**: the same user gets the same answer on every host, after
every restart, in the Go backend and the Swift client. A per-request random number makes users flicker
between variants. A language's built-in string hash is no better: C++ only promises that `std::hash`
gives the same number within one run of a program, and Python's `hash()` of a string is randomized per
process, so two servers disagree.

And it must be **uniform**. The *chi-square* number measures how far counts are from equal: for every bin
take (count − expected)² / expected, and add these up. With 40 users in 4 bins, 10 are expected in each:

- counts 12, 8, 9, 11 give (4 + 4 + 1 + 1) / 10 = 1.0, ordinary luck;
- counts 25, 5, 5, 5 give (225 + 25 + 25 + 25) / 10 = 30, a broken hash.

A fair hash gives about "number of bins − 1" (the *degrees of freedom*, df: once 99 of 100 counts are
known, the last one is fixed). With 100 bins that is 99, and a fair hash goes above 148.2, the
*critical value*, only once in 1,000 tries ($p = 0.001$). Our 100,000 users in 100 one-percent bins give
109.1: uniform. A "hash" that sums the characters scores 3,168,479.

The **unit** is a design choice: the account ID keeps a user consistent across devices, a device ID
works before login, a tenant ID keeps a B2B customer's employees consistent with each other.

**Monotone staged rollout.** A user is in iff their bucket $b$ is below $p$, the rollout as a fraction.
The bucket never changes and $p$ only grows, so everyone whose bucket is below 0.05 is also below 0.20:
raising 5% to 20% adds users and never takes the feature away from one, and rolling back from 20% to 5%
removes exactly the users added. The check raises 1→5→20→50→100% over 20,000 users and removes 0 at
every step. The tempting mistake is to
re-roll at each stage (the stage inside the hash). Then a user in the old cohort stays with
probability $p_{\text{new}}$, so a raise removes $p_{\text{old}}(1-p_{\text{new}})N$ of $N$ users:
0.20 × 0.50 × 50,000 = 5,000 for 20→50%, and `./run architecture/feature_flags` measures 5,083.
Multi-variant flags follow the same rule: give each variant a fixed range of $[0, 1)$ and ramp an
"eligible" percentage, because moving a boundary (50/50 → 60/40) reassigns the users in between.

**A salt per flag.** With one hash for every flag, a 10% flag and another 10% flag pick the *same*
10% of users. Two numbers show it. $P(B \mid A)$, "the probability of B given A", is the share of A's
users who are also in B: 100% here. $\phi$ is the correlation of the two yes/no answers "in A" and "in
B": 0 when they are independent, 1 when they always agree. It is 1 here. When B is at 20%, all of A (10%
of the users) is in B although chance would put only 0.1 × 0.2 = 2% in both; divided by the two standard
deviations, $\sqrt{0.1 \cdot 0.9} = 0.3$ and $\sqrt{0.2 \cdot 0.8} = 0.4$, that is
$\phi = 0.08/0.12 = 0.67$ (measured: 0.663). Every risky rollout lands on the same unlucky users and
every experiment is confounded with every other (a metric moved by A shows up in B's results). With a
per-flag salt, $P(B \mid A)$ is 10.23% and $\phi = +0.002$, as independence predicts. LaunchDarkly's
documentation describes the same recipe: the hash includes the flag key and a flag-specific salt with
the context key, into 100,000 buckets. `validate` rejects a salt reused by two flags.

![Feature flags](images/feature_flags.svg)

**What to look at:** top left, SHA-256 buckets sit inside the $\pm 3$ sd band around 1,000 users
per bucket while the character-sum hash piles 41,712 users into one bucket. Top right, the users who
*lose* the feature at each raise: 0 every time with a fixed bucket, 453 / 1,976 / 5,083 of 50,000 when
each stage re-hashes (the closed form gives 475 / 2,000 / 5,000). Bottom left, flag A at 10%: with a
salt, A's users are in B as often as anyone (green on the dotted grey line); without one, B
contains all of A as soon as B ≥ 10%. Bottom right, how fast a kill switch reaches 10,000 clients:
polling every 30 s gives a uniform delay (mean 15 s, p99 29.7 s). Push gives 0.2 s for most clients but
a p99 of 58.6 s: the 2% whose stream is down only learn when they reconnect, at a random moment within
120 s, and the slowest 1% of all clients is the slower half of that 2%, so the cut lies near 60 s. Push
with a poll as backstop has p99 11.6 s and nobody later than 30.1 s. **The tail of the slowest client,
not the median, is the kill switch's SLO.**

**Distribution: getting config to the fleet.**

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Poll** | SDK fetches every $P$ s with a version or ETag (`304 Not Modified` when unchanged) | Simple, cacheable, self-healing | Mean delay $P/2$; load $N/P$ (1,000,000 clients at 30 s = 33,333 req/s) | Most server-side SDKs; backstop for push |
| **Push / stream** | Long-lived stream (SSE, gRPC, a watch on ZooKeeper/etcd-style stores) | Sub-second for connected clients | Tail set by disconnected clients; reconnect storms after an outage | Kill switches, fast experiments |
| **Bake into the artifact** | Config shipped with the deploy | Reviewed, versioned and rolled out with the code | A change is a deploy | Rarely changed, risky settings |
| **Remote evaluation** | Ask a flag service per decision | No rules on untrusted clients | A network call and a new critical dependency per request | Mobile/web clients; otherwise evaluate locally |

**Last-known-good, or the data plane outlives the control plane.** The SDK sits on every request
path, so it must never turn a control-plane problem into a data-plane outage. `FlagClient` (1)
**validates before applying**: types, ranges, known operators, unique salts and a size limit; (2)
**keeps its last valid config** when a payload is bad or the server is down; (3) **persists it to local
disk and boots from it**, so a restart during a control-plane outage does not fall back to
compiled-in defaults.

```cpp
void poll(double now) {  // throws Unavailable if the server is down: the caller keeps serving what it has
    const std::string text = server_->fetch(now);
    Json payload;
    try {
        payload = Json::parse(text);
    } catch (const std::invalid_argument&) {
        // not even JSON: leave it null, which validate() refuses
    }
    if (!validate(payload).empty()) {  // any error: reject it and keep the last-known-good
        ++rejected;
        return;
    }
    if (!version || payload["version"].integer() > *version) {
        use(payload);
        *disk_ = text;  // the new last-known-good
    }
}
```

`run_fleet` drives 20 clients through 130 minutes: 5%, then 20%, then a generator bug that publishes
`percent: null` (the "blank fields" of the Google case in section 16) for 20 minutes, a fix at 50%, a
30-minute control-plane outage with a fleet restart in the middle, and a kill switch. `FlagClient`:
0 errors in 130,000 requests, 400 bad polls rejected, the restart boots from disk on the 50% config,
the kill switch lands on every client within a minute. `NaiveClient` (same evaluator, no validation,
no disk): 19,790 errors during the bad push (every request except the 1% that an employee rule
answers before the rollout), and 20,000 requests on compiled-in defaults after the restart: half of
your users see the feature vanish, and any flag whose safe value is not the default flips back. The
same lesson with a database: Facebook's 2010 outage began with a configuration value that clients
treated as invalid; each one tried to repair it by querying a database cluster, and errors made them
delete cache keys and query again, a feedback loop the site had to be taken down to break (Robert
Johnson, "More Details on Today's Outage", 2010). **The fallback for bad config must be cheap: keep
the old value.**

**Config is code; roll it out like code.** Keep flags and config in version control with review and
an owner; validate in CI by running the *real* consumer on the new file (a type check alone passes
an oversize file; the consumer's limit, as in Cloudflare's case, does not); then roll the change
out in stages by cell with a bake time and automatic halt (section 10's math applies unchanged).
Facebook's Configerator paper (SOSP 2015) describes the pipeline: review, CI, an automated canary
that first deploys a config to a small set of production servers and compares their health, then
the fleet; it reports a config canary catching a log spew on 20 servers and aborting. There is a
tension: kill switches must be fast, general config must be slow. Resolve it by giving the fast
path only one power, moving a flag *toward* a known-safe state (off, or a lower percentage), and
sending everything else through the staged pipeline.

```mermaid
flowchart LR
    Dev["Engineer edits flag<br/>in the config repo"] --> Review["Review + CI<br/>validate, run real consumer"]
    Review --> Store["Config service<br/>versioned payloads"]
    Store --> Canary["Stage 1: canary cell"]
    Canary --> Waves["Stages 2..n: cells in waves<br/>bake time, auto-halt"]
    Kill["Kill switch<br/>fast path, off only"] --> Store
    Waves --> SDK["SDK in every service<br/>validate, evaluate locally"]
    Canary --> SDK
    SDK --> Disk[("Last-known-good<br/>on local disk")]
    Disk --> SDK
    SDK --> Log["Exposure log<br/>flag, variant, reason"]
```

**Flag debt.** $k$ independent boolean flags give $2^k$ code paths; nobody tests 1,024 combinations
for 10 flags. Give every release flag an owner and an expiry, alert on flags at 100% for weeks, and
delete the dead branch. Never reuse a flag: in 2012 Knight Capital repurposed a flag that had once
activated its retired "Power Peg" code; one of eight servers had not received the new code, the flag
woke Power Peg up there, and Knight lost more than \$460 million in about 45 minutes (SEC order,
2013).

**When not to use a flag.** Data and schema changes (a flag cannot un-write data; use expand/contract,
section 12); security fixes (ship them, don't make them switchable); and a small team whose deploy
and rollback already take five minutes. Exposure logging (who saw which variant, when, and why) and
the statistics of reading an experiment belong to [`../observability/`](../observability/). For the
whole service at scale (a flag control plane serving millions of SDKs, streaming vs polling
propagation, region-loss behaviour and the rollout guardrails), see the interview design
[`../interviews/36-feature-flags.md`](../interviews/36-feature-flags.md).

## 14. Platforms and cost: containers, Kubernetes, serverless, FinOps

**Platforms, briefly.** Containers package a service; **Kubernetes** schedules, restarts, scales and
rolls them out, which makes the per-service operational floor uniform, at the price of a complex
system to run and bin-packing waste. **Serverless** bills per request and compute-second and scales
to zero: ideal for spiky or low-volume work, expensive at sustained volume, with cold starts. Busy
most of the day: reserved capacity; idle most of the day: pay-per-use.

**Cost is an architecture property.** `monthly_bill` in `service_graph.hpp` prices 2,000 req/s with
30 KB responses (5.18 billion requests a month) at approximate list prices (vCPU-hour \$0.048, inter-AZ
\$0.01/GB each direction, internet egress \$0.09/GB, storage \$0.10/GB-month; check current prices).
CPU is a rate times a time: each second brings 2,000 × 0.010 s = 20 seconds of work, so 20 vCPU are busy
at any moment, and keeping them only half busy takes 40:

| Line item | Modular monolith | 12 microservices | 12 microservices, 50% target | Arithmetic |
|---|---|---|---|---|
| Compute, business logic | \$1,402 | \$2,002 | \$1,705 | 20 busy vCPU (2,000 x 10 ms); / 50% target = 40 vCPU x 730 h x \$0.048 |
| Compute, RPC + sidecars | \$0 | \$961 | \$818 | +9.6 busy vCPU (8 calls x 0.6 ms); 29.6 / 35% = 85 vCPU; at 50%, 59.2 < the 72-vCPU floor (12 x 6) |
| Cross-AZ traffic | \$0 | \$3,318 | \$3,318 | 5.18e9 x 8 calls x 6 KB = 249 TB x 2/3 cross-AZ x \$0.02 |
| Internet egress | \$13,997 | \$13,997 | \$13,997 | 5.18e9 x 30 KB = 155.5 TB x \$0.09 |
| Storage | \$500 | \$500 | \$500 | 5 TB x \$0.10 |
| **Total** | **\$15,898** | **\$20,778** | **\$20,337** | +31% (+28% at equal utilization) for the same product |

**The utilization assumption.** The monolith autoscales one big pool at a 50% CPU target. The 12
services are assumed to average 35%, because each keeps its own headroom: N+1 replicas, spikes that
don't cancel out across small pools, per-service autoscaling lag (`MICRO` in `service_graph.hpp`).
That assumption is worth only \$440 of the \$4,880 premium. At an equal 50% target
(`MICRO_EQUAL_UTIL`) the services need 59.2 vCPU, but the per-service floor of 12 x 6 = 72 vCPU binds,
so compute is \$2,523 instead of \$2,963 and the premium is still \$4,439 (+28%): three quarters of it
is cross-AZ traffic, which no utilization target touches.

![Cost breakdown](images/cost_breakdown.svg)

**What to look at:** left, egress is 88% of the monolith's bill: **egress is the surprise** in most
cloud bills, and its lever is a CDN, compression and smaller payloads
([`../networking/`](../networking/)), not the service architecture. The microservices premium is
mostly cross-AZ chatter (\$3,318, more than all business-logic compute), removed by same-AZ routing or
coarser calls. Right, per-transition orchestration at \$25 per million transitions: 10 per request
costs \$648 a month at 1 req/s and \$64,800 at 100 req/s, versus a compute floor of a few hundred
dollars in-process. Per-request pricing grows linearly forever; keep per-step services at per-job
granularity. Put a monthly \$ figure with its arithmetic and the top three levers in every design doc.

## 15. Architecture decision records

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

## 16. Case studies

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
- **Lesson for your interviews:** "Per-entity services multiply the operational floor (section 14)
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
  (section 14). Match orchestration granularity to the job, not the frame."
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

### Outage: Google Cloud Service Control, June 2025: an unflagged code path met a policy push

- **Context:** Service Control is the regional binary that checks authorization, policy and quota on
  Google and Google Cloud API requests; it reads policies from regional Spanner tables whose metadata
  is replicated globally almost instantly.
- **Problem:** on May 29 a new quota-policy feature shipped through the usual region-by-region binary
  rollout, but its code path was never exercised because only a policy change could trigger it; it
  had no error handling for blank fields and was not feature-flag protected. On June 12 a policy
  change with unintended blank fields replicated globally within seconds, the path hit a null
  pointer, and Service Control crash-looped in every region: 503s across many Google Cloud products.
  The prepared "red button" was rolled out within about 40 minutes, but in large regions such as
  us-central1 restarting tasks overloaded the Spanner table (no randomized exponential backoff) and
  full recovery there took about 2 h 40 min.
- **What they did:** per the incident report: require changes to critical binaries to be feature-flag
  protected and off by default, propagate globally replicated data incrementally with time to
  validate, modularize Service Control to fail open, audit for randomized exponential backoff
  (sections 10 and 13; the staged-rollout and LKG mechanics in `feature_flags.hpp` and `cells.hpp`).
- **Trade-off / what it cost:** slower propagation of global policy data, and a flag per change to
  carry and later delete.
- **Lesson for your interviews:** "A staged binary rollout proves nothing about a path that only
  config activates: the flag that guards the code and the data that triggers it each need their own
  staged rollout."
- **Source:** Google Cloud Service Health, incident report "Multiple GCP products are experiencing
  Service issues", June 2025.

### Outage: Cloudflare, November 2025: a generated feature file the proxy couldn't load

- **Context:** Cloudflare's proxy reads a Bot Management "feature file" that is regenerated every
  five minutes from a ClickHouse query and propagated to every machine on its network, so bot
  detection reacts quickly to new threats.
- **Problem:** a database permissions change made the query return duplicate rows; the file doubled in
  size and exceeded the proxy's preallocated limit of 200 features, and the new FL2 proxy panicked on
  the unhandled error, serving HTTP 5xx from 11:20 UTC. Because only part of the ClickHouse cluster
  had been updated, good and bad files alternated every five minutes, which at first looked like an
  attack.
- **What they did:** stopped generating and propagating the bad file, manually inserted a known-good
  file into the distribution queue and restarted the proxy (core traffic largely normal by 14:30, all
  systems by 17:06); follow-ups include hardening ingestion of Cloudflare-generated configuration
  "in the same way we would for user-generated input" and more global kill switches for features
  (section 13: `validate` before apply, last-known-good on failure).
- **Trade-off / what it cost:** validation and staged propagation slow a file whose purpose is to
  react within minutes.
- **Lesson for your interviews:** "Internally generated config is untrusted input: the consumer
  validates it, refuses it and keeps serving the last known good version instead of crashing."
- **Source:** Cloudflare blog, "Cloudflare outage on November 18, 2025".

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Service boundaries | Splits by entity; microservices by default | Splits by bounded context and data ownership; computes the call path's availability and latency | Starts from team topology and rate of change; modular monolith unless a named force requires a split; plans how boundaries evolve over 3 years |
| Cross-service consistency | "Use a distributed transaction" | Saga with compensations, idempotency keys, outbox | Places the pivot deliberately; holds with TTLs plus reconciliation; moves boundaries so key invariants stay inside one aggregate |
| Blast radius | Retries and health checks | Bulkheads, timeouts, circuit breakers, multi-AZ | Cells, shuffle sharding, rollout waves with a computed blast radius; invests in time-to-detect because it dominates the math |
| Migration | Big-bang cutover | Dual write + backfill | CDC + versioned backfill + verification + shadow reads + reversible cutover, each phase shippable alone |
| Releasing change | Deploy and hope; roll back with another deploy | Feature flags, percentage rollouts, a kill switch per risky feature | Config and flags held to the deploy pipeline's bar (validated, staged by cell, last-known-good in every client); flag debt budgeted and deleted |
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
- **Lead with the dominant cost term.** The microservices premium in section 14 (about \$4,900 a
  month, \$4,400 even at equal CPU utilization) is noise next to one engineer and decisive at 100x;
  egress (\$14,000) dominated either way.
- **The config system is the biggest blast radius you own.** It touches every host in seconds, so
  it gets the deploy pipeline's discipline (review, validation by the real consumer, staged rollout
  by cell, automatic halt) plus a fast path that can only move flags toward safe, and every
  consumer keeps its last-known-good config (section 13).
- **Ownership is architecture.** Three new services are three new on-call duties; if the org can't
  staff them, the design is wrong.

## 18. Practical tips, debugging and common interview mistakes

- **"p99 doubled after we split the service."** Count the sequential hops on the hot path and
  multiply by the per-hop tail probability (section 1): five hops with a 0.2% slow-hop rate put the
  slow hop in the p99. Fix: parallelize independent calls, collapse chatty ones, cache
  reference data, or merge the services.
- **Orphaned holds or "stuck" sagas.** Look for a step without an idempotency key, a compensation
  that is not idempotent, or an orchestrator whose state is not durable. Add a reconciliation job
  that finds sagas older than their deadline and drives them to a terminal state.
- **Shadow reads show mismatches.** Classify them first: lag (the key has an unapplied change) vs
  real divergence (section 12). Alert only on the second.
- **"Users say the new feature keeps appearing and disappearing."** The bucket isn't stable: a
  per-request random number, a per-process `hash()`, a unit ID that changes (device vs account), or
  a percentage that went down and up. Log the evaluation `reason` and bucket with every exposure
  (section 13); the same user must get the same answer on every host.
- **Two experiments "both" moved the same metric.** Check whether their flags share a salt (or no
  salt): correlated cohorts confound them, and $P(B \mid A)$ is 100% instead of $P(B)$.
- **Interview mistakes:** proposing microservices before knowing the team size; drawing a box per
  noun; "use a distributed transaction" across services; dual writes to a database and a queue; no
  answer for "what happens if this call times out?"; multi-region active-active with no conflict
  story; a migration with no rollback; cells with a shared database behind them.

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Monolith vs modular monolith vs microservices?
   <details><summary>Answer</summary>

   A monolith is one deployable with in-process calls and usually one database. A modular monolith is
   one deployable whose modules have enforced interfaces and own their tables. Microservices deploy
   independently, own their data and talk over the network: independent deploys, scaling and
   isolation, paid for with latency, partial failure and no cross-service transactions.

   **Follow-up:** You run a modular monolith; when should one module become a service? — When you
   can name the force: its deploys are measurably blocked by others, it needs different hardware or
   scaling (GPUs, 10x the traffic), a different security or reliability posture, or its failures
   must be isolated. If it already owns its tables and is only called through its interface,
   extraction is a strangler route plus a data migration (section 12); if not, fix that first,
   in-process.

   </details>
2. [Senior] Ten services on the critical path at 99.9% each: request availability?
   <details><summary>Answer</summary>

   $0.999^{10} = 0.990045$: about 5,232 minutes down a year instead of 526. Cut required
   dependencies, add fallbacks that make them optional, move work off the synchronous path.

   **Follow-up:** The ten services all share one database and one network. Does $a^n$ still hold? —
   Their failures now overlap: two services down in the same hour cost one bad hour, not two, so $a^n$
   overstates the downtime they cause. But the shared database is a required node of every path and
   caps the request at its own availability. Model
   shared dependencies as explicit nodes of the tree and spend there (replicas, cells, section 10),
   not on the ten services.

   </details>
3. [Senior] Bounded context vs aggregate?
   <details><summary>Answer</summary>

   A bounded context is a part of the domain with its own model and language, the natural unit for a
   service or team. An aggregate is a cluster of objects inside a context kept consistent in one
   transaction; invariants inside it are immediate, across aggregates eventual.

   **Follow-up:** A transfer must debit one account and credit another atomically. Make both one
   aggregate? — No: an aggregate spanning accounts serializes every transfer through one version.
   Keep accounts as aggregates and model the transfer as a process (a saga with a pending state), or
   make the journal entry the aggregate: one append-only double-entry record whose two legs commit
   together, with balances as projections.

   </details>
4. [Senior] Conway's law and the inverse Conway maneuver?
   <details><summary>Answer</summary>

   Systems copy the communication structure of the organization that builds them (Conway, 1968). The
   inverse maneuver shapes teams to match the desired architecture, e.g. one stream-aligned team per
   bounded context.

   **Follow-up:** Your target architecture needs a platform team nobody wants to fund. What do you
   do? — Make the cost of its absence visible: duplicated plumbing, incidents and lead time that
   stream teams spend on the same problems. Start small (an enabling team, or a thin platform with
   one internal customer and a product owner) and measure adoption; if the org still won't staff it,
   simplify the architecture to what the org can own.

   </details>
5. [Senior] When synchronous calls, when events?
   <details><summary>Answer</summary>

   Sync for queries and commands whose result the user needs now; events for work after the response
   and for propagating state. Sync couples availability and latency; events decouple them at the cost
   of eventual consistency and a flow that is harder to see.

   **Follow-up:** Product wants the order page to show 'payment confirmed' instantly, but payment is
   async. — Show a pending state and push the result when the event lands (WebSocket or a short
   poll), or authorize synchronously with a tight timeout and fall back to pending. Choose with the
   p99 of the event lag in hand: it is a UX contract, not only a technical choice.

   </details>
6. [Senior] API gateway vs BFF vs service mesh?
   <details><summary>Answer</summary>

   Gateway: the external entry point for TLS, auth, rate limits, routing. BFF: a per-client API owned
   by that client's team, aggregating backend calls. Mesh: sidecar proxies handling service-to-service
   mTLS, retries, timeouts and telemetry, configured by a control plane.

   **Follow-up:** The mesh control plane is down for an hour. What still works? — If sidecars keep
   their last-known-good config, existing routes, policies and mTLS keep working until certificates
   expire or endpoints move; new deploys and scale-ups get no routes. So certificate lifetimes and
   the data plane's LKG must outlast the control plane's worst outage (section 13).

   </details>
7. [Senior] Fowler's three kinds of event-driven architecture?
   <details><summary>Answer</summary>

   Event notification (small event, consumers may call back), event-carried state transfer (event
   carries the state; consumers keep local copies), event sourcing (events are the source of truth).

   **Follow-up:** Event notifications make 40 consumers call the producer back at once. Fix? — Carry
   the fields consumers need in the event (event-carried state transfer) so they keep a local copy,
   or serve callbacks from a cache or read replica, and add jitter to consumer reactions. The price
   is duplicated data and a schema you must now version.

   </details>
8. [Senior] How does an event store prevent lost updates?
   <details><summary>Answer</summary>

   Append is a compare-and-set on the stream version; a stale writer gets a conflict, reloads,
   re-decides and appends again. In `event_sourcing.hpp`: 300 races, 0 overdrafts with the check, 300
   without.

   **Follow-up:** One stream takes 500 appends a second and conflicts dominate. Now what? — The
   aggregate is too hot: split it (sub-accounts, sharded counters), route all commands for a stream
   through a single writer (a partition leader or actor) so conflicts can't happen, or use
   commutative operations that need no version check.

   </details>
9. [Senior] What is CQRS and what problem does it introduce?
   <details><summary>Answer</summary>

   Separate write models (aggregates) from read models (projections per query, built from events).
   Read models lag, so authors may not see their writes: return state from the command, wait for the
   projection checkpoint to pass the write's position, or read the write model.

   **Follow-up:** A projection bug wrote wrong balances for a week. Recover. — Fix the code, rebuild
   a new projection from position 0 next to the old one, compare, then switch reads (blue/green);
   the log is the source of truth, so nothing is lost. Know the rebuild time in advance (log length
   / events per second), because it is your recovery time.

   </details>
10. [Staff] How do snapshots change replay cost; how do you pick the interval?
    <details><summary>Answer</summary>

    A load costs $k$ applies without snapshots, about $N/2$ with one every $N$ events. Work per event
    $r N/2 + C/N$ is smallest where the two terms are equal, at $N^{\ast} = \sqrt{2C/r}$ (10 for $C = 50$,
    $r = 1$). Short streams need none.

    **Follow-up:** You change the aggregate's state shape. What happens to existing snapshots? —
    Snapshots are a cache: version them and drop or migrate them on load, falling back to a full
    replay. If a snapshot ever becomes the source of truth, a schema change becomes a data
    migration.

    </details>
11. [Senior] How do you evolve event schemas in an immutable log?
    <details><summary>Answer</summary>

    Add only optional fields, never change a field's meaning (new event type instead), upcast old
    versions on read with pure per-event functions, copy-transform the store for big changes, and
    version published events like an API.

    **Follow-up:** A consumer needs a breaking change to a published event. Roll it out. — Publish
    v2 next to v1 (a new topic or a version field), move consumers one at a time with a deadline,
    watch who still reads v1, then stop producing it: expand/contract (section 12) applied to
    events, with a schema registry enforcing compatibility.

    </details>
12. [Staff] How do you erase a user's personal data in an event-sourced system?
    <details><summary>Answer</summary>

    Keep PII out of events (references to a deletable store) or crypto-shred: per-subject keys, delete
    the key. Projections must drop decrypted copies, and key backups need the same retention rule.

    **Follow-up:** The key vault is backed up nightly with 35-day retention. Are you compliant? —
    Only if the deadline allows it: the deleted key lives in backups for 35 days. Either fit backup
    retention inside the legal window or back keys up separately with per-key tombstones that a
    restore replays, so restoring a backup never resurrects a forgotten key.

    </details>
13. [Staff] Why not two-phase commit across microservices?
    <details><summary>Answer</summary>

    Every participant must support prepare/commit, locks are held across round trips, it blocks if the
    coordinator dies after prepare, and third parties (card processors) don't offer it. Sagas trade
    isolation for availability and autonomy.

    **Follow-up:** Two services share one Postgres cluster. Why not one local transaction across
    them? — It works, and it fuses them back into one service: shared schema changes, locks and
    load. If the invariant is that tight, merge them or give the invariant one owner; otherwise use
    a saga.

    </details>
14. [Staff] Compensatable, pivot, retriable: where does the payment go?
    <details><summary>Answer</summary>

    Compensatable steps can be semantically undone; the pivot is the go/no-go point; retriable steps
    follow it and must eventually succeed. The charge is usually the pivot, with reversible holds before
    it so confirmations after it can't fail for business reasons.

    **Follow-up:** A compensation fails because the refund API is down for an hour. Now what? —
    Compensations are retriable steps: retry with backoff and the same idempotency key, alert after
    a deadline, and expose the state ('refund pending') to users and support. Design them so they
    cannot fail for business reasons.

    </details>
15. [Staff] Choreography or orchestration for a five-step order flow?
    <details><summary>Answer</summary>

    Orchestration: an explicit flow with timeouts, compensations, visibility and an owner. Choreography
    suits 2–3 stable steps; beyond that the implicit flow is hard to change and debug.

    **Follow-up:** The orchestrator is on the critical path of every order. How is it not the new
    SPOF? — Partition saga state by saga ID, keep the log on a replicated store, make workers
    stateless so any can resume any saga, and run one per cell. It becomes tier-0 and needs at least
    the SLO of checkout itself.

    </details>
16. [Staff] The orchestrator crashes right after sending "charge card". What happens?
    <details><summary>Answer</summary>

    A new orchestrator rebuilds state from the log, sees `step_started` without `step_done`, and
    re-sends the charge with the same idempotency key: the payment service returns the stored result
    or executes it now. Exactly one charge. The check crashes after each of 23 log positions.

    **Follow-up:** The provider's idempotency keys expire after 24 h and your orchestrator was down
    for two days. — Don't blindly re-send: first query the provider by your own reference (the order
    ID in the charge metadata) to learn whether the charge happened, then decide. Outages longer
    than any key TTL need reconciliation, not retries.

    </details>
17. [Staff] Reserving a room times out three times. Compensate?
    <details><summary>Answer</summary>

    Yes: the outcome is unknown, so cancel with the same key. Cancel is idempotent and leaves a
    tombstone if the reservation never arrived, so a late reserve is refused. A definitive "sold out"
    needs no compensation.

    **Follow-up:** The cancel reaches the hotel before the delayed reserve. What prevents a ghost
    booking? — The tombstone: a cancel on an unknown key is recorded, so the late reserve with that
    key is refused. Tombstones need a TTL longer than any message delay, or the ghost comes back
    after they expire.

    </details>
18. [Staff] What is a semantic lock and what must come with it?
    <details><summary>Answer</summary>

    A visible "pending" marker from a compensatable step (a hold). It needs a TTL or reconciliation
    job so a lost saga can't lock inventory forever, and a policy for readers (wait, fail, or treat as
    taken).

    **Follow-up:** Holds expire after 15 minutes but some payments take 20. What breaks? — The seat
    can be sold between expiry and the charge. Have the live saga heartbeat to extend its hold, or
    re-check and re-reserve just before the pivot and refund if that fails; set the TTL from the
    p99.9 saga duration, not the mean.

    </details>
19. [Staff] What does a durable execution engine do, and what does it require?
    <details><summary>Answer</summary>

    It records activity results and timers in an event history and, after a crash, replays the
    workflow code against it. Workflow code must be deterministic (no direct clocks, randomness or
    I/O) and versioned when it changes under running instances.

    **Follow-up:** You must change workflow code while 100,000 instances are mid-flight. — Version
    the code: new instances take the new branch, running ones replay the old one (a version marker
    recorded in their history), or old instances drain on old workers. Delete the old branch only
    when no history can replay it.

    </details>
20. [Staff] Why is a dual write to a database and a broker wrong?
    <details><summary>Answer</summary>

    A failure between the writes leaves them inconsistent with no record. Use a transactional outbox
    or CDC. In `migration.hpp`, dual writes with 1% failures lose 27 writes and leave 9 keys divergent.

    **Follow-up:** The outbox grows 50 GB a day, the single relay lags 10 minutes at peak, and
    consumers need per-aggregate order. Scale the relay without breaking order. — Partition the
    outbox by aggregate ID (hash into N buckets), run one relay per bucket with a lease and
    fencing token so two relays never publish the same bucket, and publish to a topic keyed by
    aggregate ID so order holds per key, not globally. Delete published rows in batches (or
    partition the table by day and drop old partitions) instead of row-by-row deletes, or switch
    to log-based CDC on the outbox table, which reads the WAL instead of polling. Duplicates still
    happen on relay failover: consumers keep deduplicating by event ID.

    </details>
21. [Principal] Migrate a 2 TB table to a new database with no downtime.
    <details><summary>Answer</summary>

    Snapshot at LSN $s$; tail CDC from $s$; backfill with version-conditional writes and tombstones;
    catch up; verify with range hashes and repair; shadow reads with lag-aware comparison; cut over
    with a brief freeze and drained lag; reverse CDC for a rollback window; contract. Throttle the
    backfill and go tenant by tenant or cell by cell when possible.

    **Follow-up:** Halfway through, product wants a schema change on the new store. Accept? — Not
    mid-flight: verification needs old and new to mean the same thing. Finish to a verified cutover
    with the same logical schema, then run the change as its own expand/contract; if it truly can't
    wait, put it in the transform with its own verification and rollback.

    </details>
22. [Staff] Waves of 1/2/4/6/7 of 20 cells, 60 minutes apart, mean time-to-detect 30 minutes: expected
    tenants hit by a bad deploy?
    <details><summary>Answer</summary>

    $\sum_i w_i e^{-a_i/D} = 0.05 + 0.1e^{-2} + 0.2e^{-4} + 0.3e^{-6} + 0.35e^{-8} = 0.068$, so 6.8%, vs
    100% all at once. With a 240-minute mean time-to-detect it is about 52%: detection matters most.

    **Follow-up:** The bug hits only 1% of requests in a cell, so detection is slow. What helps
    most? — Shrink $D$: alert on cell-relative error rates, compare the new cell against an old one
    statistically (canary analysis), and drive synthetic traffic through the risky path; then
    lengthen only the first bake. More waves without a smaller $D$ barely help (52% exposed at
    $D = 240$ min).

    </details>
23. [Staff] Shuffle sharding, 100 workers, 5 per tenant: who does a poison tenant take down?
    <details><summary>Answer</summary>

    Fully down: $1/\binom{100}{5} \approx 1.3 \times 10^{-8}$ of tenants. About 23% share at least one
    worker and survive if clients retry on their other workers.

    **Follow-up:** Random shards can make two big tenants share 4 of 5 workers. Can you do better? —
    Yes: place tenants under a maximum-pairwise-overlap constraint (re-draw candidates that share
    too many workers with existing big tenants), and give the very largest tenants their own cell.
    Random placement is fine for the average tenant; the constraint protects the ones that matter.

    </details>
24. [Staff] Active-active with LWW: how many writes do you lose on a hot key?
    <details><summary>Answer</summary>

    At rate $\lambda$ per region and delay $d$: $2\lambda^2 d$ concurrent pairs per second and
    $2\lambda(1 - e^{-\lambda d})$ lost writes per second; about 2,600 an hour at 2 writes/s and
    100 ms. Use single-home per key, CRDTs or synchronous writes where losses are unacceptable.

    **Follow-up:** Region clocks are 300 ms apart. What does LWW do now? — The fast-clock region
    wins concurrent writes and can even beat a causally later write from the other region (the later
    write carries the older timestamp and is dropped). Use hybrid logical clocks or version vectors
    to detect concurrency, or single-home the key.

    </details>
25. [Principal] The CTO wants to "move to microservices" next year for a 150-engineer monolith.
    <details><summary>Answer</summary>

    Measure what hurts first (deploy lead time, change failure rate, cross-team incidents, scaling hot
    spots). Usually step one is a modular monolith with enforced boundaries and owned tables. Then
    extract only modules with a named force, each via a strangler-fig route, CDC data migration and a
    rollback plan; budget platform work, on-call and the cost premium; define success metrics upfront.

    **Follow-up:** Six months in, two services are extracted and deploy lead time hasn't moved. —
    Ask whether the bottleneck was ever the architecture: if lead time is dominated by flaky tests,
    review queues or a shared release train, extraction can't move it. Re-measure, fix the dominant
    term and pause further extractions; sunk cost is not a reason to continue.

    </details>
26. [Staff] You raise a rollout from 5% to 20%. Which users get the feature, and how do you guarantee
    that nobody who had it loses it?
    <details><summary>Answer</summary>

    Bucket each user once: $b = \text{hash}(\text{flag salt}, \text{user ID})$ mapped to $[0, 1)$ with
    a stable hash (SHA-256, never a per-process `hash()` or a per-request random number), and serve the
    feature iff $b < p$. The bucket never changes, so everyone with $b < 0.05$ also has $b < 0.20$: the
    raise adds the users with $0.05 \le b < 0.20$ and removes nobody (0 in the check). Re-hashing at each
    stage would remove $p_{\text{old}}(1 - p_{\text{new}})N$ users, 5,083 of 50,000 for 20→50%. Salt
    per flag so two flags' cohorts are independent: $P(B \mid A)$ is 10.2% with salts, 100% without.

    **Follow-up:** Users see different variants on their phone and their laptop. Why, and what changes?
    — The randomization unit is the device or an anonymous ID instead of the account. Hash the account
    ID once the user is logged in, and decide what happens at login (keep the pre-login variant for the
    session, or accept the switch and exclude those users from the experiment's analysis).

    </details>
27. [Principal] A config push took the whole fleet down in 90 seconds. Redesign how config reaches
    production.
    <details><summary>Answer</summary>

    Config is code: version control, review, an owner, and CI that runs the *real* consumer on the
    new file. Roll it out like a deploy: a canary cell, then waves by cell with bake time and an
    automatic halt on health signals (section 10's math), never global replication in seconds. Every
    consumer validates before applying, keeps the last-known-good config in memory and on disk, and
    boots from disk when the control plane is down (`FlagClient`: 0 errors through a bad push; the
    naive client: 19,790). Guard new code paths with flags that default to off (Google, 2025) and
    treat generated config as untrusted input (Cloudflare, 2025). Keep a fast emergency path that can
    only move flags toward safe, and drill it.

    **Follow-up:** The emergency kill switch is distributed by the same config system that is broken.
    Now what? — It must not be: give the kill path an independent channel (a small separate store, or
    a file the SDK checks first that the host-management system can write), with its own drills. With
    static stability the data plane keeps its last config while the control plane is down, and the
    kill path still works.

    </details>

## 20. Exercises

The "Break it" exercises edit the module's own code; `git restore architecture/` brings it back. To
write its core functions from scratch, use `./run tools/build_mode start architecture`.

1. **Break it (event store).** In `EventStore::append`, delete the `if` that compares
   `*expected_version` with the current version. Predict which checks fail and why, then run
   `./run architecture/architecture_check`.

   <details><summary>Observed</summary>

   Exactly two lines fail: "append with a stale expected_version is rejected, store unchanged" and
   "optimistic concurrency: 300 racing withdrawals, no overdraft" (0 conflicts detected): racing
   withdrawals now overdraw, exactly like the negative control, which still passes.

   </details>

2. **Break it (saga).** In `Orchestrator::resume`, compensate only steps in `s.done` instead of
   `s.started`. Predict which invariant breaks under lost responses, then confirm with the saga checks.

   <details><summary>Observed</summary>

   Only "all-or-nothing + money conserved under faults and crashes" fails (1,000 sagas: 684
   committed, 316 compensated). A reservation that executed but whose response was lost is never
   cancelled: a leaked hold inside a compensated trip. The crash-at-every-record check still passes,
   because its two scripted sagas lose no responses: only the fault-injection run exercises "started
   but not done".

   </details>

3. **Break it (migration).** In `run_cdc`, make the backfill write blindly (`fresh.put` instead of
   `fresh.put_if_newer`). Predict whether any check fails. Then also disable the `verify_and_repair`
   call and predict again.

   <details><summary>Observed</summary>

   With only the blind backfill, no check fails: `verify_and_repair` silently repairs the stale keys
   (76-106 per seed for seeds 0-2, 91 for seed 5; print `r.repaired`). Disable the repair too and
   four migration lines fail: "CDC + versioned backfill + verify ends identical", "CDC with 5% apply
   failures ...", "after cutover, reverse CDC keeps the old store identical" and "shadow reads ..."
   (212 unexplained CDC mismatches). Only the naive negative control still passes. A non-zero
   repair count is a bug report, not a success.

   </details>

4. **Break it (feature flags).** In `FlagClient::poll`, delete the `if (!validate(payload).empty())`
   block so the client applies whatever parses (what many hand-rolled SDKs do). Predict which check
   fails and what lands on the client's disk during the bad push.

   <details><summary>Observed</summary>

   Only the last-known-good line fails ("0 bad polls rejected"): 19,790 errors and 20,000 requests
   served by the bad version 3, the same numbers as the naive client. The restart at minute 80 still boots cleanly only because
   version 4 overwrote the bad file on disk at minute 60; had the outage started during the bad push,
   every restarted client would have booted from the bad config. Validation must come before
   persistence.

   </details>

5. **Choreography.** Implement the booking saga as choreography: each service subscribes to the
   previous event and emits the next; compensation is triggered by failure events. Reuse
   `check_invariants` and count how many places know the full flow. Success: 0 invariant
   violations over 1,000 sagas with the same 10% + 10% lost requests/responses and crashes as
   section 2 (reference, orchestrated: 688 committed, 312 compensated, 6,066 calls); report your
   message count against 6,066 and the number of services that encode the step order (1 for the
   orchestrator; every participant for choreography).
6. **Hold TTLs.** Give holds an expiry and add a reconciliation sweep that cancels expired holds of
   non-terminal sagas. Make the "no durable log" variant pass the invariant check *eventually* and
   measure seat-minutes wasted as a function of the TTL. Reference: without TTLs that variant
   abandons 57 sagas (42 violations). Success: 0 violations after the last sweep, and wasted
   seat-minutes within 10% of (abandoned holds) x (TTL + sweep interval / 2), linear in the TTL.
7. **Projection lag and read-your-writes.** Make projections asynchronous (process N events per tick)
   and add a `wait_for(position)` API. Add a check that a client that waits for its write's position
   always reads its own write. Success: 0 read-your-writes violations in 10,000 write-then-read pairs
   at a lag of 50 events, and a negative control without `wait_for` whose violation rate is close to
   the fraction of reads issued while their write is still inside the lag (report both).
8. **Per-tenant migration.** Extend `CellRouter::move` to drive `run_cdc` for one tenant's keys and
   flip the pointer only after verification; check no write is lost while 20 tenants move.
   Success: `divergence` is 0 for every moved tenant, no write is acknowledged and then missing, and
   every cell stays at or under its capacity of 80 throughout (reference loads before the moves:
   57-67 units in `./run architecture/cells`).
9. **Cost lever.** Add a CDN with hit ratio $h$ to `monthly_bill`: a byte served from the CDN's cache
   (a hit) costs an assumed \$0.02/GB, a miss still pays the full \$0.09/GB egress price. Also add
   same-AZ routing for internal calls. Find the hit ratio at which the microservices bill drops below
   today's monolith bill. Reference: egress is 155,520 GB, so it costs \$13,997 without a CDN and
   \$3,110 if every byte is a hit. The microservices bill without egress is \$6,781, so it equals the
   monolith's \$15,898 when $6781 + 13997(1-h) + 3110h = 15898$, i.e. at $h = 0.45$. With 90% same-AZ
   routing (cross-AZ share 0.1 instead of 2/3) the rest of the bill is \$3,961 and $h = 0.19$ is enough.
   Success: your break-evens match these to 0.01, and you name what same-AZ routing costs (uneven load
   across AZs, failover capacity).
10. **Multi-variant flags and sample-ratio mismatch.** Extend `Flag` with weighted variants, each
    owning a fixed range of $[0, 1)$, plus an "eligible" percentage. Add checks that (a) ramping
    eligibility from 10% to 50% never moves a user between variants, (b) re-weighting 50/50 to
    60/40 by moving the boundary reassigns about 10% of eligible users (within ±0.3 percentage points,
    3 standard errors, for 100,000 users), and (c) a chi-square test on the observed variant counts
    flags a deliberately biased assignment (a sample-ratio mismatch). Reference: with 100,000 eligible
    users and a 50/50 split, a 51/49 bias gives $\chi^2 = 2 \times 1000^2 / 50000 = 40$, far above the
    $p = 0.001$ critical value 10.83 (1 degree of freedom); an unbiased assignment must stay below it.
    For so few bins compute the p-value with `chi2_sf` from `common/stats.hpp`; the approximation in
    `chi2_critical` is only good for many bins (it gives 11.16 here).
11. **Design: payment ledger.** Write a one-page design (template in [`../principal/`](../principal/))
    for a ledger service with event sourcing, double-entry invariants inside one aggregate, a refund
    saga with a payment provider that has no idempotency keys of its own, and a migration from a
    mutable `balances` table. Compare with
    [`../interviews/17-payment-system.md`](../interviews/17-payment-system.md).

    Success criteria:
    - Names the aggregate that holds the double-entry invariant and shows why a transfer is one
      append, with the expected conflict rate at peak (appends/s per stream). Reference: a hot
      merchant stream at 50 appends/s with a 5 ms read-decide-append window: 50 × 0.005 = 0.25 other
      appends are expected in the window, so the chance of none is $e^{-0.25} = 0.78$ and 22% of the
      attempts conflict: retry, or split the stream.
    - The refund saga names its pivot, every compensation, and how a lost response is resolved
      without provider idempotency keys (query by your own reference before retrying).
    - The migration from `balances` is phased (snapshot at an LSN, versioned backfill, verify,
      shadow reads, reversible cutover) with a rollback plan for each phase.
    - States the monthly cost of the event store at your volume, with the arithmetic. Reference:
      500 transfers/s x ~1 KB of events = 43 GB/day, ~16 TB after a year; x 3 replicas x
      \$0.10/GB-month ≈ \$4.7k/month at the end of year one, growing linearly (the log is never
      deleted; snapshots speed up loads, they do not shrink it).
    - Scores >= 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
12. **Design: cells for a CI platform.** Design the cell layout of a GitHub-Actions-like platform
    ([`../interviews/28-ci-cd-platform.md`](../interviews/28-ci-cd-platform.md)): what is in a cell,
    what is global, how a tenant is placed and moved, and the expected blast radius of a bad runner
    image rolled out in waves.

    Success criteria:
    - Lists exactly what is global (router, identity, billing) and how each global piece survives a
      control-plane outage (static stability, last-known-good).
    - Computes the expected share of tenants hit by a bad runner image with `expected_blast` for
      your wave plan and two values of the mean time-to-detect. Reference, the module's `WAVES`
      plan (1/2/4/6/7 of 20 cells, 60-minute bake): 6.8% at a 30-minute mean detection, 29.9% at
      120 minutes. State which detection time your telemetry actually achieves.
    - Gives cell size and count with the arithmetic (jobs/s per cell, runners per cell) and the
      cost of the per-cell fixed overhead in \$/month.
    - Describes moving a large tenant between cells with no lost job (section 12's recipe) and a
      rollback plan.
    - Names the trade-off accepted (cross-cell features, rebalancing cost) and when you would not
      use cells.

## 21. Resources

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
- Pete Hodgson, *Feature Toggles (aka Feature Flags)*, martinfowler.com, 2017.
- Chunqiang Tang et al., *Holistic Configuration Management at Facebook*, SOSP 2015 (Configerator,
  Gatekeeper, canaried config changes).
- LaunchDarkly documentation, *Percentage rollouts* (hashing with a per-flag salt into 100,000
  buckets).
- Google Cloud, incident report for the 12 June 2025 Service Control outage, Google Cloud Service
  Health; Cloudflare, *Cloudflare outage on November 18, 2025*; Robert Johnson, *More Details on
  Today's Outage*, Facebook Engineering, 2010.
- U.S. SEC, *In the Matter of Knight Capital Americas LLC*, Release No. 34-70694, 2013.
