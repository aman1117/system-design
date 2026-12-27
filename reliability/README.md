# Reliability: staying up when everything around you is failing

Most outages at scale are not caused by a machine dying; they are caused by the system's own
reaction to a small failure: retries that triple the load, queues that turn a 10-second blip into an
hour of useless work, a health check that removes the last healthy servers. In this folder you build
the defences from scratch and measure them: six rate limiters (token bucket, leaky bucket as meter
and as queue, GCRA, fixed window, sliding log, sliding window counter) and three ways to distribute
one, timeouts and deadlines, retries with every AWS jitter variant, retry budgets, a circuit breaker
state machine, bulkheads, Google's client-side adaptive throttling, per-tenant fair queueing
(deficit round robin), hedged requests, a discrete-event simulation of a **metastable failure** and
four ways out of it, the blast-radius math of cells and shuffle sharding, and a rolling deploy that
shows why instances must go lame duck before they stop. No Resilience4j, no Envoy, no Redis: you see
every line, and a check tests every claim.

> **Prerequisite:** [`../estimation/`](../estimation/) (Little's law, queueing delay and tail
> latency: this module is what happens when utilisation goes past 1),
> [`../networking/`](../networking/) (load balancers, connection timeouts),
> [`../api_design/`](../api_design/) (idempotency keys: what makes a retry safe).
> Pairs with [`../observability/`](../observability/) (you cannot shed load you cannot see).
>
> **Used by:** [`../interviews/02-rate-limiter.md`](../interviews/02-rate-limiter.md),
> [`../interviews/07-notification-system.md`](../interviews/07-notification-system.md),
> [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md),
> [`../interviews/19-job-scheduler.md`](../interviews/19-job-scheduler.md),
> [`../interviews/23-stock-exchange.md`](../interviews/23-stock-exchange.md),
> [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md),
> and the cell-based architecture in [`../architecture/`](../architecture/).

<!-- maths -->
> **Maths for this module:** [Series and parallel](https://github.com/aman1117/math/blob/main/reliability/README.md#series-and-parallel) (chains and copies) · [Retries and storms](https://github.com/aman1117/math/blob/main/reliability/README.md#retries-and-storms) (retry storms) · [Geometric sums](https://github.com/aman1117/math/blob/main/sequences_sums/README.md#geometric-sums) (retries across layers) · [Little's law](https://github.com/aman1117/math/blob/main/queueing/README.md#littles-law) (concurrency limits) · [Why waiting explodes near full load](https://github.com/aman1117/math/blob/main/queueing/README.md#why-waiting-explodes-near-full-load) (overload) · [Jitter](https://github.com/aman1117/math/blob/main/randomness/README.md#jitter) (backoff) · [Failures that come together](https://github.com/aman1117/math/blob/main/reliability/README.md#failures-that-come-together) (one cause, many failures). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#reliability).
<!-- /maths -->

## Files

The headers hold the code; the program with the same name is short and prints what the code
measures.

| File | What it teaches |
|------|-----------------|
| `rate_limiters.hpp`, `rate_limiters.cpp` | `TokenBucket`, `LeakyBucketMeter`, `GCRA`, `LeakyBucketQueue` (a shaper), `FixedWindow`, `SlidingLog`, `SlidingWindowCounter` behind one `allow(now)`; `accuracy_table`; `simulate_distributed` (central counter, static split, local + sync). |
| `resilience.hpp`, `resilience.cpp` | `timeout_from_latencies`, `Deadline`, `backoff` (constant, exponential, and three kinds of jitter), `simulate_contention`, `RetryBudget`, `stack_amplification`, `retry_math`, `CircuitBreaker`, `Bulkhead`, `AdaptiveThrottle` (Google SRE), `simulate_hedging`, each with a simulation. |
| `metastable.hpp`, `metastable.cpp` | Discrete-event simulation (`OverloadSim`) of clients with timeouts and retries in front of a FIFO server: a 10-s trigger leaves it stuck at 0 goodput; `no_retries`, `budget`, `shed`, `lifo` recover. `goodput_curve`: congestion collapse. |
| `shuffle_sharding.hpp`, `shuffle_sharding.cpp` | `overlap_pmf` (hypergeometric), `assign` (none / cells / shuffle), `blast_radius` of a poison customer, `simulate_blast_radius`, `overlap_histogram`. |
| `fair_queue.hpp`, `fair_queue.cpp` | Per-tenant **fair queueing**: `DRRQueue` (deficit round robin with weights and per-tenant queue caps) vs a shared `FifoQueue`; `service_trace` + `max_unfairness` (brute-force fairness over every interval); `simulate_tenants` (a flooder vs quiet tenants). |
| `draining.hpp`, `draining.cpp` | `rolling_deploy` under Poisson traffic with a load balancer that learns of terminations late; `Shutdown` policies: kill on SIGTERM, drain only, LB retry of refused connections, **lame duck** (preStop delay, grace period); `pre_stop_sweep`. |
| `limiter_visual.cpp` | Request by request: a token bucket draining, GCRA's single timestamp agreeing with it, the window-boundary attack on fixed window vs sliding counter vs sliding log. |
| `reliability_check.cpp` | 46 checks in under 1 s: limiter invariants by brute force, exact token bucket == GCRA, jitter, budgets, breaker transitions, bulkhead, throttle, hedging, metastable, shuffle sharding, graceful shutdown, DRR fairness bound; negative controls (fixed window 2N, sliding counter ~2N on a ramp, no jitter, no bulkhead, no mitigation, kill on SIGTERM, preStop shorter than propagation, a shared FIFO under a flooder). |
| `make_figures.cpp` → `images/` | The ten figures below, computed by the code above (~1 s). |

### Suggested order

1. Read sections 1–2 (failure is normal; timeouts and deadlines).
2. Read section 3, then run `./run reliability/resilience` and find the retry-storm table and the
   243x amplification in its output.
3. Read sections 4–6 (circuit breakers, bulkheads, overload, load shedding and fair queueing) and
   run `./run reliability/fair_queue`.
4. Read section 7 and run `./run reliability/metastable`: watch the `none` row stay at 0 goodput
   long after the trigger is gone, then read `OverloadSim` in `metastable.hpp` top to bottom.
5. Read section 8 and run `./run reliability/limiter_visual` (press Enter between steps), then
   `./run reliability/rate_limiters`.
6. Read sections 9–10 (distributed rate limiting, backpressure).
7. Run `./run reliability/reliability_check`: every claim so far, checked in under a second.
8. Read sections 11–15 (hedging, degradation and health checks, deployment safety and graceful
   shutdown, cells and shuffle sharding, disaster recovery); run `./run reliability/draining` and
   `./run reliability/shuffle_sharding`.
9. Read the case studies (16) and the principal-level lens (17); answer the interview questions
   (19) out loud; do the exercises (20).

Run everything from the repo root. `./run` builds the program first if needed; each one then
finishes in seconds. Redraw the pictures with `./run reliability/make_figures`. Every simulation
runs on simulated time with a seeded random generator, so you get the same numbers as this README.

---

## 1. Failure is normal: the arithmetic of staying up

**The problem.** A single server that fails once every three years sounds reliable. A fleet
of 10,000 such servers loses one every $\frac{3 \times 365}{10{,}000} \approx 0.11$ days, i.e.
about **9 servers a day**. With 100,000 disks at a 1.5% annualised failure rate you replace
about 1,500 disks a year. Jeff Dean's LADIS 2009 talk listed, for a typical new Google cluster's
first year, on the order of a thousand machine failures, thousands of disk failures and a couple
of dozen rack failures. At scale, "something is broken" is the steady state, not an event.

**Availability** is the fraction of time (or requests) that works. Know the nines by heart:

| Availability | Downtime per year | Per 30-day month | What it takes |
|---|---|---|---|
| 99% ("two nines") | 3.65 days | 7.2 h | one server, manual restarts |
| 99.9% | 8.76 h | 43.2 min | redundancy, automated failover, on-call |
| 99.95% | 4.38 h | 21.6 min | multi-AZ, safe deploys |
| 99.99% | 52.6 min | 4.3 min | no human in the recovery loop, cells, fast rollback |
| 99.999% | 5.26 min | 26 s | multi-region active-active, extreme change control |

The arithmetic: a year has 365 × 1,440 = 525,600 minutes, so availability $A$ allows
$(1 - A) \times 525{,}600$ minutes of downtime. At 99.99% that is 52.6 minutes: one incident where a
human takes 5 minutes to acknowledge and 20 to diagnose burns half the year's budget. Four nines
require automation, not heroics.

**Composition.** Suppose you need two services, each up 99% of the time: both are up 0.99 × 0.99 =
98% of the time. Now suppose you have two copies at 99% and any one is enough: both are down only
0.01 × 0.01 = 0.01% of the time. So dependencies in **series** (you need all of them) multiply their
availabilities; redundant copies in **parallel** (you need any one) multiply their *failure*
probabilities. With $A_i$ for the availability of part $i$, and $\prod$ meaning "multiply them all":

```math
A_{\text{series}} = \prod_i A_i \qquad\qquad A_{\text{parallel}} = 1 - \prod_i (1 - A_i)
```

A request that touches 10 services, each at 99.9% and failing independently, succeeds with
probability $0.999^{10} = 0.990$: your "three nines" components give a two-nines product. Two
replicas at 99% give $1 - 0.01^2 = 0.9999$, four nines, but only if they are *independent*: replicas
that share a power feed, a config push or a retry storm fail together. Much of this module removes
correlation: jitter for retries (section 3), bulkheads and cells for customers (sections 5, 14), AZs
for power and network (section 15).

**Fail-stop vs gray failure.** Fail-stop is easy: the process crashes, the health check fails,
the load balancer removes it. **Gray failures** (Huang et al., HotOS 2017) are broken for users
but healthy to the failure detector: a dying disk that answers health checks in 1 ms but takes
30 s per real request; a NIC dropping 2% of packets. Detect failure from *the client's* view
(error rate and latency as seen by callers, [`../observability/`](../observability/)).
**Metastable failures**, the hardest kind, stay down after the trigger is gone (section 7).

## 2. Timeouts and deadlines

**The problem.** Without a timeout, a call to a hung dependency waits forever, holding a thread, a
connection and memory. By Little's law the number of requests in flight is $L = \lambda \cdot W$
(arrivals per second × seconds each one stays): at 50 req/s, a dependency that goes from 20 ms to
"hangs until the 1-s timeout" raises in-flight calls from 1 to 50 (with a 30-s default timeout,
1,500). Your thread pool runs out and *you* are down too: a **cascading failure**.

**How to set a timeout.** Measure the healthy latency distribution and pick the false-timeout rate
you accept: a timeout at the p99.9 (the time that 99.9% of calls stay under) aborts ~0.1% of
healthy-but-slow calls; add headroom:

```cpp
// resilience.hpp
inline double timeout_from_latencies(const std::vector<double>& latencies, double p = 99.9, double headroom = 1.5) {
    return percentile(latencies, p) * headroom;
}
```

On the long-tailed distribution used for hedging in section 11 (p99 = 323 ms, p99.9 = 487 ms)
this gives 730 ms. Too low and you retry calls that would have succeeded, adding load when the
dependency is slow; too high and you hold resources for nothing. Set a separate, short
**connect timeout** (an in-region handshake takes ~1 ms, [`../networking/`](../networking/)).

**Deadlines, not timeouts, across a call chain.** If the client, the edge and the backend each
use a 1-s timeout, then when the database is slow the client is long gone while three layers keep
working for it. That waste is what turns overload into collapse (section 6). Propagate an
**absolute deadline** and let each hop use only what is left:

```cpp
// resilience.hpp
struct Deadline {
    double expires_at = 0;

    double remaining(double now) const { return std::max(0.0, expires_at - now); }
    bool expired(double now) const { return now >= expires_at; }
    /// Deadline for a downstream call, keeping `reserve` seconds to handle the reply.
    Deadline child(double now, double reserve = 0.0) const { return {std::max(now, expires_at - reserve)}; }
};
```

The edge spends 50 ms, keeps 50 ms for the reply, passes 900 ms on; the backend checks
`expired(now)` **before** expensive work. gRPC does this (the `grpc-timeout` header carries the
remaining budget); the `shed` mitigation in `metastable.hpp` drops queued requests whose `Deadline`
expired (section 7).

**Trade-offs.** Send *remaining* time, not a timestamp (clocks differ), and every hop must honour
it. Some work must outlive the caller: a payment that reached the card network must complete and
be reconciled (idempotently, [`../api_design/`](../api_design/)).

## 3. Retries: backoff, jitter, budgets and amplification

**When a retry is safe.** Only if the operation is **idempotent** (GET, full PUT, DELETE, or a
write with an idempotency key, [`../api_design/`](../api_design/)) and the failure is
**transient** (timeout, 503, connection reset). Never retry a 400 or 403; honour `Retry-After`.

**Why retries help.** If each attempt fails independently with probability $p$, then all $k$
attempts fail with probability $p^k$, so the request succeeds with probability $1 - p^k$. What does
it cost? Attempt 1 always happens. Attempt 2 happens only if attempt 1 failed (probability $p$),
attempt 3 only if both failed ($p^2$), and so on. Add these up to get the average number of attempts
($\mathbb{E}$ means "average of"):

```math
\mathbb{E}[\text{attempts}] = 1 + p + p^2 + \dots + p^{k-1} = \frac{1 - p^k}{1 - p}
```

The short form comes from calling the sum $S$ and subtracting $pS$: all middle terms cancel, so
$S - pS = 1 - p^k$. (At $p = 1$ you cannot divide by $1 - p$, but every term is 1, so $S = k$.)

At $p = 0.01$, two attempts lift success from 99% to 99.99% for 1.01x load (`retry_math`,
confirmed by Monte Carlo in the check): cheap availability **when failures are independent and
rare**. **Why retries hurt:** under *overload* $p$ grows with load. At $p = 0.5$ three attempts
cost 1.75x; at $p = 1$ every client sends $k$ times the traffic to a service already drowning.

![Retry success vs load, and amplification through a call stack](images/retry_amplification.svg)

**What to look at:** the middle panel, the load multiplier, is flat near $p = 0$ and steep
exactly where the service struggles. On the right, every layer of a call stack makes 3 attempts
and the deepest is down: it receives exactly 3, 9, 27, 81 and **243x** the user requests
(`stack_amplification`). Retrying only at the edge keeps 3x at any depth; a 10% retry budget per
layer gives 1.11x at depth 1 and 1.67x at depth 5.

**Rule 1: retry at one layer** (the edge), and make inner layers fail fast.

**Rule 2: back off exponentially, with jitter.** Exponential backoff waits
$\min(\text{cap}, \text{base} \cdot 2^{n})$ before retry $n$, but clients that failed together
wait the *same* time and return together. Jitter randomises the wait; the variants from Marc
Brooker's *Exponential Backoff And Jitter* (AWS Architecture Blog, 2015), in `backoff()`:

```cpp
// resilience.hpp, backoff(): seconds to wait before retry number `attempt`
const double exp = std::min(cap, base * std::pow(2.0, attempt));
if (kind == "none") return base;
if (kind == "exponential") return exp;  // no jitter
if (kind == "full") return rng.uniform(0, exp);
if (kind == "equal") return exp / 2 + rng.uniform(0, exp / 2);
if (kind == "decorrelated") return std::min(cap, rng.uniform(base, (prev > 0 ? prev : base) * 3));
```

`simulate_contention` releases 100 clients at once against a server that completes 5 requests
per 10-ms slot and rejects the rest instantly:

| Backoff | Total calls | Last client done | Peak attempts per slot (after 30 ms) |
|---|---|---|---|
| none (constant 10 ms) | 1,050 | 0.19 s | 85 |
| exponential, no jitter | 1,050 | 110.2 s | 90 |
| full jitter | 419 | 0.37 s | 31 |
| equal jitter | 414 | 0.49 s | 48 |
| decorrelated jitter | 374 | 0.32 s | 21 |

You can compute the first two rows by hand. Clients that wait the same time return in one wave, and
five of them finish per wave: 100 + 95 + ... + 5 = 1,050 calls. With exponential backoff the waits
double from 20 ms to 5.12 s (10.22 s in total), then ten waits at the 10-s cap follow: 110.2 s.

![Retry waves with and without jitter](images/retry_jitter.svg)

**What to look at:** on the left the unjittered clients return as blocks of 95, 90, 85, 80 and 75 at
20, 60, 140, 300 and 620 ms, each 15–19x the server's capacity. Exponential backoff *alone* did not
reduce the work (1,050 calls, same as constant backoff: in the middle panel the orange line lies on
the wide red one); it stretched the herd over 110 s. Full jitter: 2.5x fewer calls, done in 0.37 s.
Constant backoff finishes first only because rejections are free in this toy; in production each
rejected call costs CPU and connections, so total calls is the number to watch. Brooker's post
reached the same verdict with a different simulation: any jitter beats none; full and decorrelated
do least work.

**Rule 3: cap retries with a budget.** A per-request limit bounds one request, not the fleet. A
`RetryBudget` deposits `ratio` tokens per first attempt and spends one per retry, so
$\text{retries} \le \text{initial} + \text{ratio} \cdot \text{first attempts}$: load at most
$1 + \text{ratio}$ plus a small floor. The check confirms it layer by layer: with a 10% budget and
10 initial tokens, a layer that gets $c$ calls forwards at most $1.1c + 10$, so 1,000 requests
become at most 1,110, then 1,231, 1,364, 1,511 and 1,672 calls at depth 5 (1.672x; measured 1.667x).
Healthy dependency: the budget is irrelevant; dead one: +10% instead of +200%. The Google SRE book
recommends at most 3 attempts per request and a per-client retry ratio below 10%; gRPC retry
throttling and Finagle's `RetryBudget` implement the same idea.

**Trade-offs.** Retries hide failures from your metrics too: count attempts and first-attempt
failures separately. For latency-critical reads, a hedge (section 11) beats retry-after-timeout;
without idempotency, do not retry at all.

## 4. Circuit breakers

**The problem.** During a 30-s outage a caller at 50 req/s with a 1-s timeout still sends 1,500
doomed calls, each holding a thread for a second and adding load to a dependency trying to
recover. Stop calling it, probe occasionally, resume when it is back.

**The mechanism** is a three-state machine (Michael Nygard, *Release It!*, 2007):

```mermaid
stateDiagram-v2
    [*] --> Closed
    Closed --> Open: failure rate at least 50% of last 20 calls
    Open --> HalfOpen: open_for of 5 s elapsed
    HalfOpen --> Closed: all 3 probes succeed
    HalfOpen --> Open: any probe fails
```

```cpp
// resilience.hpp, CircuitBreaker
bool allow(double now) {
    if (state == Open && now >= opened_at + o.open_for) move(now, HalfOpen);
    if (state == Open) return false;  // fail fast: no call, no thread, no load
    if (state == HalfOpen) {
        if (probes_sent >= o.probes) return false;
        ++probes_sent;  // let a few probes through
    }
    return true;
}
```

`record(now, success)` appends outcomes to a rolling window (the last `window` calls) while closed
and trips when at least `min_calls` are recorded and the failure rate reaches the threshold; in
half-open a single failure re-opens and `probes` successes close. The check drives it through a
scripted sequence and asserts the exact transitions:
`open@9.0 -> half_open@14.5 -> open@14.8 -> half_open@20.0 -> closed@20.3`.

![A 30-s outage with and without a circuit breaker](images/circuit_breaker.svg)

**What to look at:** without a breaker (red) the caller sends ~50 calls/s into the dead
dependency and ties up ~50 thread-seconds per second (Little: 50 req/s × 1 s). With it (green)
the first second still costs 44 calls (in flight before any failure came back); it trips at
21.3 s and then lets **three probes through every ~6 s** (5 s open, then the three calls that
arrive in half-open all hang 1 s, and the first failure re-opens it). Over the outage:
**1,457 calls and thread-seconds without, 65 with**. It closes at 50.4 s.

**Design choices.** *Window:* count-based (last 20 calls) or time-based with a `min_calls` floor
so 1 failure in 2 calls at 3 AM does not trip. *Failure:* timeouts and 5xx, never 4xx. *Scope:*
per downstream host (like Envoy's outlier ejection) rather than per service, so one bad replica
does not cut off all. *When open:* fail fast or serve a fallback (section 12).

**When not to.** In front of a dependency you *must* call (the primary database) it only turns
slow errors into fast ones (still frees threads). Breakers on every hop cascade: an inner one
opening looks like failures to the outer one. Tuned too sensitive, it flaps and causes outages.

## 5. Bulkheads and isolation

**The problem.** A server with 40 shared threads serves endpoint A (healthy dependency,
200 req/s × 20 ms = 4 threads) and B (sick dependency, 20 req/s × 2.5-s hang = 50 threads
wanted). B takes all 40 and A, which has nothing wrong with it, fails. **The mechanism**, named
after a ship's watertight compartments: a bounded pool (semaphore, thread or connection pool)
per dependency.

```cpp
// resilience.hpp
class Bulkhead {
  public:
    explicit Bulkhead(int limit) : limit(limit) {}

    bool try_acquire() {
        if (in_use >= limit) return false;
        ++in_use;
        return true;
    }
    void release() { --in_use; }

    int limit, in_use = 0;
};
```

`simulate_bulkhead`: **A's success rate is 0.700 with a shared pool, 1.000 with a 10-thread
bulkhead for B.** B fails either way; the failure stays in its compartment. Size each bulkhead by
Little's law ($\lambda \cdot W_{\text{p99}}$ plus headroom). Hystrix used a thread pool per
dependency (10 threads by default), paying a thread hand-off per call; semaphore bulkheads
(Resilience4j, Envoy's `max_requests`) avoid it but cannot interrupt a hung call. The same idea
repeats at every scale:

| Scope | Mechanism | Protects against |
|---|---|---|
| Thread / connection pool | per-dependency semaphore or pool | one slow dependency exhausting the process |
| Process / container | CPU and memory limits (cgroups) | a noisy neighbour on the same host |
| Tenant | per-tenant quotas and rate limits (section 8), per-tenant fair queues (section 6) | one customer's flood or poison request |
| Shard / cell | independent copies of the whole stack (section 14) | a bad deploy or poison request reaching everyone |
| Availability zone / region | static stability (sections 14–15) | power, network and natural disasters |

**When not to.** Bulkheads fragment capacity (5 pools of 10 waste threads one pool of 50 would
share); one sized below healthy concurrency causes the rejections it should prevent.

## 6. Overload: congestion collapse, load shedding, admission control and fair queueing

**The problem.** Let $\rho$ be arrivals ÷ capacity: how busy the server is. Below capacity, latency
grows like $\frac{1}{1 - \rho}$: at 50% busy this factor is 2, at 90% it is 10, at 99% it is 100
([`../estimation/`](../estimation/)). Above capacity the queue grows without bound; clients time
out, but the server keeps serving their requests, and by the time a request reaches the head it is
older than the timeout: **every reply is wasted**, the server is 100% busy and its **goodput** is
zero. This is congestion collapse (first described for TCP in the 1980s). `goodput_curve` runs the
server of `metastable.hpp` (capacity 100 req/s, 1-s timeout, no trigger) for 40 s per load:

| Offered (req/s) | 50 | 80 | 100 | 110 | 120 | 150 | 200 | 300 |
|---|---|---|---|---|---|---|---|---|
| FIFO, no protection | 49.7 | 79.4 | 99.9 | **2.9** | **0.0** | 0.0 | 0.0 | 0.0 |
| deadline drop + admission control | 49.7 | 79.4 | 100.2 | 101.1 | 100.5 | 103.5 | 100.4 | 99.2 |
| adaptive LIFO | 49.7 | 79.4 | 99.6 | 100.4 | 100.8 | 99.6 | 97.8 | 97.2 |

![Congestion collapse](images/goodput_vs_load.svg)

**What to look at:** red falls off a cliff: at 110 req/s (10% overload) goodput is 2.9 req/s, at 120
it is 0, because once the queue holds more than one timeout of work every reply is late. Green
(shedding) and purple (adaptive LIFO) stay near capacity at 3x overload. Shedding costs nothing even
at exactly $\rho = 1$: here it equals FIFO (100.2 vs 99.9), and over 20 seeds it averages 98 req/s
where FIFO averages only 80, because a random queue sometimes grows past the timeout. Green's 103.5
req/s at 150 offered is not a bug: service times are exponential with *mean* 10 ms, and in this
seed's 30-s window the always-busy server's 3,105 services averaged 9.66 ms (20 seeds give 97-104
req/s), so capacity is an average, not a hard ceiling.

**Load shedding** rejects work you cannot finish in time, early and cheaply, so the work you
accept succeeds. In the order a request meets them:

1. **Admission control.** Reject (503/429) when estimated queueing delay exceeds a threshold
   (`metastable.hpp`: queue length / capacity > 0.5 s, half the timeout). Prefer a *concurrency*
   limit ($\text{throughput} \times \text{latency}$, Little); adaptive limiters (Netflix's
   `concurrency-limits`, TCP-Vegas-style) learn it from latency.
2. **Drop expired work at dequeue** using the propagated deadline (section 2).
3. **Adaptive LIFO and CoDel.** Under overload FIFO makes *everyone* wait too long; LIFO serves the
   newest (still-waiting) clients and lets old requests expire. Facebook described adaptive LIFO
   with **CoDel** (Nichols and Jacobson, 2012), which drops when queueing delay stays above a
   target (e.g. 5 ms) for an interval (e.g. 100 ms): bursts pass, standing queues do not.
4. **Prioritise.** Checkout over recommendations, user-facing over batch, never shed health checks.
   Google tags requests CRITICAL_PLUS, CRITICAL, SHEDDABLE_PLUS, SHEDDABLE and sheds from the
   bottom.
5. **Throttle at the client**, since rejections still cost the backend CPU. Google's SRE book
   ("Handling Overload"): each client tracks, over two minutes, `requests` (attempted, including
   ones it rejected itself) and `accepts` (accepted by the backend), and rejects locally with

```math
p_{\text{reject}} = \max\left(0,\ \frac{\text{requests} - K \cdot \text{accepts}}{\text{requests} + 1}\right)
```

```cpp
// resilience.hpp, AdaptiveThrottle
double reject_probability(double now) {
    trim(now);  // forget what is older than the window
    const auto n = static_cast<double>(requests.size()), a = static_cast<double>(accepts.size());
    return std::max(0.0, (n - k * a) / (n + 1));
}
```

The backend then sees about $K$ times what it accepts: of $n$ requests the client rejects about
$n - K \cdot \text{accepts}$ itself, so it sends the other $K \cdot \text{accepts}$.
`simulate_throttle` (demand 400 req/s, backend accepts 100): the backend receives 399/s unthrottled,
197/s with $K = 2$, 105/s with $K = 1.1$. Larger $K$ wastes more backend work but notices recovery
sooner; the book uses 2.

**Per-tenant fair queueing: the noisy neighbour.** Shedding protects the server, not the
tenants on it. With one shared FIFO, capacity goes to whoever *sends* most: one tenant's retry
storm or batch import fills the queue, and everyone else waits behind it and is dropped at the
same rate. The fix is a queue per tenant served by **Deficit Round Robin** (Shreedhar and
Varghese, SIGCOMM 1995): visit the non-empty queues in turn; each visit adds a quantum (times the
tenant's weight) to its credit, and it dequeues while the next request's cost fits:

```cpp
// fair_queue.hpp, DRRQueue::pop (shortened): t is the tenant at the head of the round
if (!granted_) {
    t.deficit += quantum_ * weights_.get(name, 1.0);
    granted_ = true;
}
const Request next = t.queue.front();
if (next.cost <= t.deficit) {
    t.queue.pop_front();
    t.deficit -= next.cost;
    return next;
}
active_.pop_front();  // not enough credit: next tenant's turn
active_.push_back(name);
granted_ = false;
```

It is O(1) per request (when quantum × weight ≥ the largest request cost, the paper's condition;
smaller quanta cost extra rounds), handles requests of different cost, and gives **max-min
fairness**: tenants asking for less than their share get all of it, the rest is split by weight. The
paper bounds the gap between two backlogged tenants' service by $Q + 2 \cdot \text{Max}$ (quantum
plus two maximum request costs) over *any* interval; the check measures every interval of 40 random
traces by brute force: worst 7 cost units against a bound of 9, while a shared FIFO drifts to 603
units apart when one tenant sends 3x as much. `simulate_tenants` (one server of 100 req/s, costs 1-3
units, a flooder at 400 req/s and three quiet tenants at 10 req/s, queues of 50):

| Policy | Quiet tenants served | Quiet tenants p99 | Flooder served |
|---|---|---|---|
| shared FIFO (negative control) | 23-25% of demand | 600 ms | 92 req/s |
| DRR, a queue per tenant | **100%** | **95 ms** | 70 req/s (all that is left) |

With every tenant flooding and weights 1/1/2/4, DRR splits capacity 12.1/12.7/25.4/49.8%. The
same idea runs at every layer: Linux's `fq_codel` qdisc (DRR over flows with CoDel per flow),
weighted fair sharing of API capacity per customer, and per-tenant queues in front of shared
workers (the AWS backlog case in [`../messaging/`](../messaging/) section 18). **Its limits:**
state per tenant (millions of tenants are hashed into a bounded set of queues, 1,024 by default
in `fq_codel`, accepting collisions), fairness only at this one queue (a tenant can still exhaust a
downstream database: pair it with per-tenant rate limits, section 8), and it shares a *bottleneck*
fairly; it does not add capacity.

**When not to shed.** Never shed acknowledged writes or the middle of a multi-step transaction
(shed at the *start*). Clients must treat 503/429 as "back off", or rejections become a retry storm
(in the next figure, 70 calls/s become up to 207 attempts/s).

## 7. Metastable failures: when the overload outlives the trigger

**The problem.** Bronson et al. (*Metastable Failures in Distributed Systems*, HotOS 2021) named
a pattern behind many outages: a **trigger** (load spike, deploy, cache flush, network blip)
pushes a system from its stable state into a bad one, and a **sustaining effect**, usually a
reliability mechanism such as retries, keeps it there after the trigger is gone. Restarts do not
help; added capacity often does not either.

```mermaid
flowchart LR
    T["Trigger:<br/>capacity drops 60% for 10 s"] --> Q["Queue grows"]
    Q --> L["Queueing delay > client timeout"]
    L --> TO["Clients time out"]
    TO --> R["Clients retry: up to 4x load"]
    R --> Q
    L --> W["Server serves requests<br/>whose clients left"]
    W --> G["Goodput = 0,<br/>server 100% busy"]
    G --> Q
```

`metastable.hpp` is the smallest such system: 70 new calls/s (Poisson) to one FIFO server of
capacity 100 req/s; 1-s timeout per attempt, immediate retry, up to 4 attempts. In the good state
the server is 70% busy and the queue is short: with random arrivals and service times the average
wait is $\rho / (\text{capacity} - \text{arrivals}) = 0.7 / 30$ s = 23 ms. At t = 20 s the trigger
cuts capacity to 40% for 10 s.

```cpp
// metastable.hpp, the client: a failed attempt (timeout or rejection) becomes another one
void retry(double t, int id) {
    const Attempt a = attempts_[id];
    if (answered_[a.call] || !retries_on_ || a.number + 1 >= o_.max_attempts) return;
    if (budget_ && !budget_->can_retry()) return;
    send(t + rng_.uniform(0, 0.01), a.call, a.number + 1);
}
```

| Mitigation | Goodput 0–20 s | 20–30 s (trigger) | 30–60 s | 90–120 s | Max queue | Verdict |
|---|---|---|---|---|---|---|
| none | 69.2 | 15.4 | **0.0** | **0.0** | 17,661 | stuck (metastable) |
| no_retries (control) | 69.2 | 15.4 | 60.4 | 70.5 | 230 | recovers |
| retry budget 10% | 69.2 | 15.4 | 41.2 | 70.4 | 363 | recovers |
| shed (deadline drop + admission) | 69.2 | 39.5 | 69.3 | 70.8 | 21 | recovers |
| adaptive LIFO | 69.2 | 40.9 | 72.1 | 70.4 | 1,249 | recovers |

![Metastable failure timeline](images/metastable_timeline.svg)

**What to look at:** every curve drops during the trigger (orange band), but red never comes back:
from t = 24 s to the end, 90 s after the trigger ended, goodput is exactly 0. The middle panel shows
why: over the last minute 282 attempts/s arrive on average (70 new × ~4) against capacity 100, and
in the last 80 s the server spends 100% of its time on requests whose client gave up; the queue
reaches 17,661. The `no_retries` control shows that retries are the sustaining effect (recovered at
~35 s). The budget holds attempts at 76–82/s on average, the backlog drains, goodput is back by ~43
s. Shedding never lets the queue grow (≤ 21), so it uses all of the capacity that is left during the
trigger (39.5 of 40 req/s) and recovers as soon as the trigger ends. The other calls fail fast: they
retry at once after each rejection, which brings up to 207 attempts/s, and use up their 4 attempts
within 30 ms. That is why real clients back off (section 3). LIFO serves fresh requests first, so it
also keeps goodput at the capacity that is left.

**Recognise it:** trigger over, system still down, utilisation 100%, goodput ~0, retries high,
latency equal to the timeout. **Get out:** cut the *sustaining* load (disable retries, shed at
the edge below capacity, drop queues), then ramp traffic back. **Stay out:** budgets, deadlines,
queues bounded below the timeout, admission control, and load tests that go *past* capacity and
back down. Other sustaining effects: a look-aside cache that empties (every miss hits a database
too slow to refill it), slow error paths (failures cost more than successes), GC death spirals.

## 8. Rate limiting algorithms

**The problem.** Stop one client (a script in a retry loop, a scraper) from consuming everyone's
capacity, per key (user, API key, IP, tenant). "100 per second" sounds like one policy, but the
classic algorithms keep **different promises**; the check tests each by brute force.

| Algorithm | State per key | Promise (tested in the check) | Bursts | Use when |
|---|---|---|---|---|
| Token bucket (rate $r$, burst $b$) | tokens + last time | any interval of length $d$ admits $\le b + r d$ | up to $b$ at once | APIs: bursts allowed, average enforced (Stripe) |
| Leaky bucket as meter | level + last time | same decisions as the token bucket | same | the textbook (traffic policing) phrasing |
| GCRA | one timestamp (8 B) | same decisions as the token bucket | same | Redis limiters: one read-compare-write |
| Leaky bucket as queue | a FIFO | output spaced $\ge 1/r$, delay $\le \text{capacity}/r$ | delayed | shaping traffic *to* a fragile downstream |
| Fixed window | counter + window id | $\le N$ per aligned window | **2N across a boundary** | coarse quotas (per day, per month) |
| Sliding log | every timestamp ($8N$ B) | exactly $\le N$ in any window | none | low, exact limits (5 logins / 15 min) |
| Sliding window counter | two counters | $\le N + \text{prev} \cdot f$ | up to nearly **2N** (1.99N on a ramp attack) | high-volume per-key limits at the edge |

The **token bucket** refills `min(burst, tokens + (now - last) * rate)` and spends one token per
request (`TokenBucket::allow`, animated in step 1 of `limiter_visual.cpp`). Its promise has a short
proof: when an interval of length $d$ starts, the bucket holds at most $b$ tokens; during it at most
$r d$ tokens drip in; and each request costs one.

**GCRA** (generic cell rate algorithm, from ATM networks) stores only the *theoretical arrival time*
TAT, when the bucket would be full again. An example with 5 requests/s and a burst of 5 (step 2 of
`limiter_visual.cpp`): one token takes $T$ = 0.2 s to refill, a full bucket takes 5 × 0.2 = 1 s.
Each request pushes TAT 0.2 s into the future, and it is allowed only if TAT is then at most 1 s
ahead of the clock. At $t$ = 0.04 with TAT = 0.80: 0.80 + 0.2 − 0.04 = 0.96, allow. At $t$ = 0.05
with TAT = 1.00: 1.00 + 0.2 − 0.05 = 1.15, reject. In general, with $T = 1/r$, a request at $t$ is
allowed exactly when $\max(\text{TAT}, t) + T - t \le b T$, and then
$\text{TAT} \leftarrow \max(\text{TAT}, t) + T$. Since tokens $= b - (\max(\text{TAT}, t) - t)/T$,
"tokens $\ge 1$" is the same inequality: GCRA *is* the token bucket. The check runs both and the
leaky meter with exact fractions for times and rates (no rounding at all): **12,000 of 12,000
decisions agree**.

The **sliding window counter** weights the previous aligned window by its remaining overlap:

```cpp
// rate_limiters.hpp, SlidingWindowCounter
double estimate(double now) {
    const i64 w = window_of(now, window);  // number of the current aligned window
    if (w != current) {
        prev = current == w - 1 ? curr : 0;
        current = w, curr = 0;
    }
    const double f = (now - w * window) / window;
    return prev * (1 - f) + curr;
}
```

Bound: on admission $\text{curr} \le N - \text{prev}(1 - f)$ and the true count in $(t - W, t]$ is
at most $\text{curr} + \text{prev} \le N + \text{prev} \cdot f$ (asserted for every admitted
request). That bound is not small: with a full previous window it approaches $2N$ as $f \to 1$. The
**ramp attack** reaches it: $N$ requests just before a boundary (all still inside the sliding
window), then a steady stream through the next window; the counter discounts the previous window by
$(1 - f)$ and admits about $N f$ more, **1.99N** in one 1-s window. Even the check's random traces
reach 1.60N. Every limiter configured as "100 per second" (`./run reliability/rate_limiters`):

| Limiter | Max in any 1-s window: boundary attack | ramp attack | bursty trace | Poisson at 2x | Allowed but exact log denies | Denied but exact log allows |
|---|---|---|---|---|---|---|
| token bucket / leaky meter / GCRA | 1.00x | 1.99x | 1.79x | 1.87x | 18.3% | 0.4% |
| leaky bucket (queue) | 1.01x | 2.00x | 1.80x | 1.87x | 18.4% | 0.4% |
| fixed window | **2.00x** | 2.00x | 1.52x | 1.25x | 11.2% | 8.9% |
| sliding log | 1.00x | 1.00x | 1.00x | 1.00x | 0 | 0 |
| sliding window counter | 1.00x | **1.99x** | 1.06x | 1.05x | 2.5% | 1.6% |

![Rate limiter accuracy](images/limiter_accuracy.svg)

**What to look at:** the token-bucket family lets 1.8–2.0x the "limit" through in some 1-s window.
Not a bug: with $b = 100$ and $r = 100$ per second its promise for one second is
$b + r \cdot 1 = 200$ (measured: 199 on the ramp attack). Need "at most N in any window"? Wrong
tool. Need "average r, bursts up to b"? Right tool. The fixed window admits exactly 2x on the
boundary attack (100 in the last ms of a window, 100 in the first ms of the next), the check's
negative control. The sliding counter holds that attack to 1.00x but not the ramp (orange, 1.99x):
only the sliding log keeps every window at 1.00x. On this deliberately bursty trace the counter
disagrees with the exact log on 4.1% of requests; on real traffic Cloudflare measured 0.003% of 400
million requests (from 270,000 sources) wrongly allowed or limited, with the estimated rate off by
6% on average (*How we built rate limiting capable of scaling to millions of domains*, Cloudflare
blog, 2017). Real traffic is rarely adversarial; abusers are, so set the counter's limit at half of
what the backend can take if a 2x burst would hurt it.

**Tell the client:** 429 with `Retry-After`, plus quota headers so well-behaved clients can pace
themselves: the IETF httpapi working group's draft defines the `RateLimit-Policy` field (the
quota policy, e.g. `"burst";q=100;w=60`) and the `RateLimit` field (what remains under it, e.g.
`"burst";r=50;t=44`); many APIs still send the older non-standard `X-RateLimit-Limit`,
`-Remaining` and `-Reset` (see [`../api_design/`](../api_design/)). **When not to:** a per-tenant
limit is not capacity protection (10,000 tenants under their limits can still overload you:
section 6); per-IP limits punish everyone behind a NAT.

## 9. Distributed rate limiting

**The problem.** The limit is 100 req/s per key, but the key's requests arrive at 10 gateways,
each seeing only its share. `simulate_distributed` (Poisson traffic, 60 s, 1-s windows):

```mermaid
flowchart LR
    C["Client: one API key"] --> LB["Load balancer"]
    LB --> G1["Gateway 1<br/>local counter"]
    LB --> G2["Gateway 2<br/>local counter"]
    LB --> G3["Gateway N<br/>local counter"]
    G1 -- "central: every request" --> R[("Shared store<br/>Redis + Lua")]
    G2 -- "sync: delta every S s" --> R
    G3 -- "sync: delta every S s" --> R
```

| Strategy | Demand | Admitted / limit (mean) | Max | Round trips to the store |
|---|---|---|---|---|
| central counter | 300/s | 1.00 | 1.00 | 18,095 (one per request) |
| static split: 10/s per node | 300/s | 1.00 | 1.00 | 0 |
| static split | 150/s | 0.98 | 1.00 | 0 |
| static split, 50% of traffic pinned to one node | 150/s | **0.75** | 0.91 | 0 |
| local + sync every 10 ms | 300/s | 1.03 | 1.07 | 60,072 |
| local + sync every 100 ms | 300/s | 1.27 | 1.37 | 6,370 |
| local + sync every 500 ms | 300/s | 2.37 | 2.88 | 1,702 |
| local + sync every 1 s | 300/s | 2.93 | 3.22 | 1,120 |

1. **Central counter.** One atomic check per request: in Redis a Lua script (run without
   interleaving) that reads the TAT, applies GCRA and writes it back with an expiry, one round
   trip (~0.5 ms in-region). Exact, but adds latency, puts a hot tenant's key on one shard, and if
   Redis is down you choose **fail open** (allow: usual for API quotas) or **fail closed** (deny:
   abuse and security limits).
2. **Static split** (limit / nodes each): free, but under-admits skewed traffic: with half the key's
   traffic pinned to one node (sticky connections), the key gets 75% of what it paid for. The
   arithmetic for 150 requests/s: the pinned node sees 75 + 7.5 = 82.5 per second and admits its 10;
   the other nine see 7.5 each. That makes 10 + 9 × 7.5 = 77.5, and random seconds in which one of
   the nine sees more than 10 bring it down to 75.
3. **Local + sync every $S$:** admit against (global count at last sync + own count since).
   Between syncs nodes are blind, so overshoot ≈ the demand arriving in one interval:
   $\text{admitted} \approx \text{limit} + \text{demand} \cdot S$ (300/s, 100 ms: predicts 1.30x,
   measured 1.27x).

![Distributed limiter overshoot vs sync interval](images/distributed_limiter.svg)

**What to look at:** measurements sit on or just under the dotted
$\min(\text{demand}, \text{limit} + \text{demand} \cdot S)$. (Blue ends 2% above it: this random
trace has 153 requests/s, not exactly 150.) The right panel is the cost: syncing 10 nodes every 10
ms is 1,000 round trips/s, *more* than the central counter's 300; 100 ms costs a third of it for a
27% overshoot. Crossover: $\text{nodes}/S = \text{demand}$, here at $S = 10/300$ = 33 ms.

In practice: exact central limits for low-volume, high-value keys (logins, payments), synced or
local ones for high volume with the limit lowered to absorb the overshoot. Full design:
[`../interviews/02-rate-limiter.md`](../interviews/02-rate-limiter.md); the counter store:
[`../caching/`](../caching/), [`../partitioning/`](../partitioning/).

## 10. Backpressure

**The problem.** A consumer slower than its producer grows the queue until memory runs out or
messages are hours old. Backpressure makes the slow stage push back instead: a **bounded queue**
whose `put` blocks or fails; **credit-based flow control** (TCP's receive window, HTTP/2 and gRPC
stream windows, Reactive Streams `request(n)`); **pull instead of push** (a Kafka consumer fetches
at its own pace and the backlog waits in the durable log, [`../messaging/`](../messaging/)).

**Backpressure vs shedding.** Backpressure works where the producer can wait (batch jobs, stream
processors); at the edge the producer is a user, so you shed (section 6). Size queues by Little's
law: 1,000 msg/s with a 2-s target needs at most 2,000 slots; 1,000,000 slots is 1,000 s of hidden
latency. Backpressure propagates, so give optional sinks their own queue (a bulkhead).

## 11. Hedged requests and tail tolerance

**The problem.** Dean and Barroso (*The Tail at Scale*, CACM 2013): if a server is slow (> 1 s) for
1% of requests and a request fans out to 100 servers, $1 - 0.99^{100} = 0.63$: 63% of requests are
slow ([`../estimation/`](../estimation/)). **Hedging:** if no reply after a delay $d$, send a copy
to another replica and take the first answer; at $d$ = p95 only 5% send a copy. `simulate_hedging`
(lognormal around 10 ms plus a 100–500 ms hiccup 2% of the time):

| Policy | p50 | p99 | p99.9 | Extra load |
|---|---|---|---|---|
| no hedging | 10.1 ms | 323.0 ms | 487.0 ms | 0% |
| hedge at the p95 (17.5 ms) | 10.1 ms | **27.7 ms** | 34.6 ms | 5.0% |
| hedge at 50 ms | 10.1 ms | 60.0 ms | 67.0 ms | 2.0% |

![Hedged requests](images/hedged_requests.svg)

**What to look at:** the 2% shelf on the left is cut where the hedge fires. If the two replicas
hiccup independently, a hedged request is slow only when *both* copies do: $0.02^2 = 0.0004$, the
second shelf at 0.04%. On the right, hedging earlier shortens the tail but extra load explodes below
the p95 (28.5% at 12 ms). The paper reports a Google benchmark where hedging after 10 ms cut the
p99.9 of a 1,000-key BigTable read from 1,800 ms to 74 ms for 2% more requests. *Tied requests* send
both copies with cross-cancellation. Budget hedges, hedge only idempotent reads, never hedge
overload-induced slowness (it adds load): hedging fixes *variance*, not a slow mean.

## 12. Graceful degradation, fallbacks and health checks

**Degrade instead of failing**, as pre-built switches (**kill switches** with owners, tested in
game days): serve stale cache (fine for a product page, not a checkout total); turn off expensive
features (popular instead of personalised, a smaller LLM, lower bitrate); go read-only; queue
writes for later. **Fallbacks are dangerous:** rarely run, so least tested, and run exactly under
stress; one that calls another service moves the load there. AWS's *Avoiding fallback in
distributed systems* prefers a more reliable primary and static stability (section 14); if you
keep a fallback, exercise it continuously.

**Health checks.** A failed **liveness** probe restarts the process; a failed **readiness** probe
removes it from rotation but leaves it running (Kubernetes' distinction). **Shallow** checks miss
gray failures; **deep** checks (can I reach my database?) catch more but correlate failures:

```mermaid
flowchart TD
    D["Shared dependency slows down"] --> H["Deep health check fails<br/>on EVERY instance"]
    H --> LB["Load balancer removes<br/>all instances"]
    LB --> O["Total outage from a<br/>partial dependency problem"]
    H --> K["Liveness restarts every pod"]
    K --> S["Cold start storm: empty caches,<br/>connection floods"]
    S --> O
```

So: liveness must never depend on other services (a restart does not fix a database); readiness may
use *local* signals (warmed up, not overloaded); load balancers should **fail open** when all
targets look unhealthy (AWS ELB and Route 53 do), since "all unhealthy at once" is more likely a
broken check than a broken fleet. For example, if the whole fleet really fails once in 1,000 days
and a bad check is deployed once in 50 days, the alarm is 20 times more likely to come from the
check. Also cap how many instances automation may remove at once.

## 13. Deployment safety: most outages are changes

**The problem.** The Google SRE book estimates that roughly 70% of outages are due to changes in
a live system (binaries, config, schema, flags). Make change small, gradual, observable and
reversible.

| Technique | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Canary | 1 host / 1% of traffic, compare metrics with baseline | real traffic, small blast radius | needs traffic for a signal | every deploy |
| Waves | 1 box → 1 AZ → 1 region → rest, bake time between | bounds blast radius in space and time | slow rollouts | large, multi-region fleets |
| Blue/green | second environment, flip the router | instant rollback | 2x capacity; schema must suit both | stateless tiers |
| Feature flags | ship dark, enable per tenant / % at runtime | deploy ≠ release; kill switch | flag debt | risky features, migrations |
| Automated rollback | canary alarms roll back without a human | minutes, not an hour | noisy metrics → false rollbacks | 99.9%+ SLOs |

**Canary arithmetic.** Errors normally 0.1%; a bad build makes it 0.2%. A canary on 1% of 10,000
req/s sees 60,000 requests in 10 minutes: 60 errors expected if good, 120 if bad. Could a difference
of 60 be luck? Counts of independent rare events are random (a *Poisson* distribution): a count of
60 typically moves by $\sqrt{60} \approx 8$ (its standard deviation, written σ) and one of 120 by
$\sqrt{120} \approx 11$. The variances $\sigma^2$ add, so their difference moves by
$\sqrt{60 + 120} \approx 13.4$. A gap of 60 is 60 / 13.4 ≈ 4.5 σ, and chance alone passes 3 σ only
about once in 740 comparisons: the signal is clear. If the canary sees only 10 req/s (a 10x smaller
service), the same signal takes 100 minutes, so low-traffic services need longer bakes or synthetic
load.

Configuration is code: push it through the same waves (the Facebook case study is one command
that reached everything at once). Keep changes backward compatible so rollback always works
(expand/contract, [`../architecture/`](../architecture/)); roll back first, debug second.

### Graceful shutdown: draining and lame-duck mode

**The problem.** Every deploy, autoscale-in and node drain stops healthy instances, so how an
instance stops is on the hot path of every change. Stopping races two things: the platform tells
the load balancer to stop routing to the instance, and that news takes time to arrive (endpoint
updates reaching kube-proxy and ingress controllers, a cloud load balancer's deregistration,
every client-side balancer's next refresh); meanwhile the process gets SIGTERM. Exit at once and
both the in-flight requests and the requests still being routed to you fail.

```mermaid
sequenceDiagram
    participant CP as Control plane
    participant LB as Load balancer
    participant P as Old instance
    participant N as New instance
    CP->>N: start the surge instance, wait until ready
    CP->>P: terminate: readiness fails, preStop delay starts
    CP->>LB: remove P from the endpoints
    Note over LB: news arrives 1-3 s later,<br/>LB keeps routing to P meanwhile
    LB->>P: late requests, P still serves them
    LB->>N: new requests go to N
    Note over P: preStop over: SIGTERM, stop accepting,<br/>finish in-flight work, close idle connections
    P->>P: exit once idle, well before the grace period
    CP->>P: SIGKILL only if still running when the grace period ends
```

**Lame duck** (the Google SRE book's name for a backend that still serves but asks clients to send
new work elsewhere) fixes the race: keep serving for a pre-stop delay longer than the propagation
delay, then stop accepting, drain in-flight work and exit before the grace period ends.
`./run reliability/draining` replaces 4 instances at 200 req/s (3% of requests take 2-8 s) with a
surge instance up before each old one stops, and a balancer that learns of each termination 1-3 s
late; per rolling deploy (mean of 5 seeds, about 30,000 requests):

| Shutdown policy | Refused (routed after it stopped accepting) | Killed in flight | Failed |
|---|---|---|---|
| exit on SIGTERM | 302.6 | 51.6 | 1.18% |
| drain only (stop accepting, finish in-flight) | 302.6 | 0 | 1.01% |
| drain + balancer retries refused connections | 0 | 0 | 0 |
| **lame duck: preStop 5 s, grace 30 s** | **0** | **0** | **0** |
| lame duck, preStop 1 s (shorter than propagation) | 144.2 | 0 | 0.48% |
| lame duck, grace 6 s (shorter than preStop + longest request) | 0 | 6.2 | 0.02% |

The refusals follow from the race: each draining instance gets the rate share of the $n + 1$
routable instances for the propagation delay, $\frac{200}{5} \times 2\text{ s} \times 4 = 320$
per deploy on average (2 s is the mean of the 1-3 s delay); these seeds' delays give 303.6
expected vs 302.6 measured (the check: 1,513 measured vs 1,518 expected over 5 deploys).

![Failed requests per rolling deploy by shutdown policy](images/graceful_shutdown.svg)

**What to look at:** left, "drain only" removes the killed requests but not the refused ones,
which are the majority: the instance stopped accepting while traffic was still on its way. A
balancer that retries *connection refused* on another instance fixes them, because those
requests never started; in-flight requests are not safely retryable unless idempotent. Right, the
failures fall to zero exactly when the preStop delay reaches the longest propagation delay
(dotted lines: 1 s and 3 s). Size preStop from the slowest balancer you have, not the median.

The checklist, in the order it happens:

1. **Fail readiness first**, so no *new* routing decision picks the instance (Kubernetes marks a
   terminating pod's endpoint not-ready; cloud load balancers have an explicit deregistration).
2. **Keep serving for the propagation delay** (a Kubernetes `preStop` sleep of a few seconds;
   SIGTERM is sent only after it), because removal is asynchronous everywhere.
3. **Stop accepting, then drain:** finish in-flight requests, and end long-lived connections
   politely, since balancers stop *new* connections, not old ones: `Connection: close` on HTTP/1.1
   keep-alives, an HTTP/2 `GOAWAY` frame (RFC 9113) so clients open a new connection elsewhere,
   a maximum connection age for gRPC, a reconnect hint with jitter for WebSockets. Queue
   consumers stop polling, finish or release their messages and commit offsets on revocation
   ([`../messaging/`](../messaging/)).
4. **Bound it:** the grace period (30 s by default in Kubernetes, counted from the start of
   termination, preStop included) must exceed preStop plus the longest request you promise to
   finish; AWS load balancers wait up to the deregistration delay (300 s by default) for
   in-flight requests. Work longer than that must checkpoint and resume, not hope.
5. **Surge, don't shrink:** with `maxUnavailable=1` and no surge, 3 of 4 instances at 70%
   utilisation carry 70% × 4/3 ≈ 93% during every replacement; a surge instance keeps capacity at
   $n$ for the price of one extra instance during the deploy.

**The cost:** a rollout of $n$ instances one at a time now takes about
$n \times (\text{startup} + \text{preStop} + \text{drain})$: 100 instances at 10 + 5 + 5 s is over
half an hour, so large fleets roll in batches (25% surge) and bake between waves.

## 14. Cells, shuffle sharding and static stability

**The problem.** A poison request, a bad deploy or a runaway tenant reaches every server of a
shared fleet. Bound the **blast radius**: the fraction of customers one failure can hurt.

**Cells.** $c$ independent, identical copies of the stack, each customer routed to one by a thin
router: a failure hurts $1/c$ of customers, deploys go cell by cell, and cells have a fixed,
load-tested maximum size (scale by adding cells). AWS describes the pattern in its guidance on
cell-based architecture. Cost: the router is a new critical component, cross-cell features get
harder, a huge customer may not fit ([`../architecture/`](../architecture/)).

**Shuffle sharding** gives every customer its own *random* $k$-subset of $n$ workers instead of one
of $n/k$ fixed groups. How often do two customers share workers? Take 8 workers and shards of 2.
There are 8 × 7 / 2 = 28 different pairs. Compared with your pair, 1 is the same pair, 2 × 6 = 12
share one worker (one of your 2 and one of the other 6), and the other 15 share none. So another
customer shares both workers with probability 1/28, one with 12/28 and none with 15/28.

For the general case, write $\binom{n}{k}$ ("n choose k") for the number of different groups of $k$
out of $n$: $\binom{8}{2} = \frac{8 \cdot 7}{2 \cdot 1} = 28$ above, and
$\binom{100}{5} = \frac{100 \cdot 99 \cdot 98 \cdot 97 \cdot 96}{5 \cdot 4 \cdot 3 \cdot 2 \cdot 1} = 75{,}287{,}520$.
A shard that shares $m$ workers with yours takes $m$ of your $k$ and the other $k - m$ from the
$n - k$ that are not yours (the *hypergeometric* distribution):

```math
P(\text{overlap} = m) = \frac{\binom{k}{m}\binom{n-k}{k-m}}{\binom{n}{k}}
```

With retries inside the shard, a poison customer that kills its $k$ workers takes another
customer down only if *all* $k$ of its workers coincide, probability $1/\binom{n}{k}$:

| $n$, $k$ | $\binom{n}{k}$ | P(another customer fully down) |
|---|---|---|
| 8, 2 (the AWS article's example) | 28 | 1/28 = 3.6% (simulated 3.5%) |
| 100, 5 | 75,287,520 | $1.3 \times 10^{-8}$ |
| 2,048, 4 (Route 53's virtual name servers) | 730,862,190,080 | $1.4 \times 10^{-12}$ |

With $n = 100$, $k = 5$ and 2,000 customers, one poison customer takes down **100%** of customers
with no sharding, **5.0%** with cells of 5, and **0%** with shuffle shards, where 23.0% are degraded
(lost at least 1 of their 5 workers, $1 - \binom{95}{5}/\binom{100}{5} = 0.230$) but still up.

![Shuffle sharding blast radius](images/shuffle_sharding.svg)

**What to look at:** cells (orange) improve linearly ($k/n$), shuffle sharding (green)
combinatorially: at $k = 5$, $10^{-8}$, six orders of magnitude below cells. The dashed line is the
price: 23% of customers are *touched* and must tolerate losing part of their shard. On the right
the simulated overlaps match the formula (max error 0.0044 in the check).

**Static stability:** keep working when a dependency fails *without doing anything* (no scaling, no
failover decision, no control-plane call). AWS's *Static stability using Availability Zones* uses
EC2: running instances keep running while the control plane is impaired. For capacity: to survive
losing 1 of 3 AZs, each AZ needs half of peak, so 3 × 50% = 150% of it in total, i.e. at most 67%
utilisation normally ($\frac{n}{n-1}$ overhead for $n$ AZs). Auto-scaling during an AZ loss relies
on the control plane when it is most loaded. Keep the **data plane** independent of the **control
plane** and let it run on last known good state.

## 15. Disaster recovery, multi-region and chaos engineering

**RPO** (recovery point objective): how much data you may lose. **RTO** (recovery time
objective): how long until service is back. Synchronous replication gives RPO = 0 at a write-
latency cost; asynchronous gives RPO = replication lag ([`../replication/`](../replication/)).
A payments ledger wants RPO 0 and RTO minutes; a recommendation service can live with hours.

| Strategy | How it works | RPO | RTO | Cost |
|---|---|---|---|---|
| Backup & restore | snapshots copied to another region; rebuild on disaster | hours | hours to a day | lowest |
| Pilot light | data replicated; core infrastructure at minimum size | seconds to minutes | tens of minutes | low |
| Warm standby | scaled-down running copy, scaled up on failover | seconds | minutes | medium |
| Active-active | all regions serve; survivors absorb a lost one | ~0 to seconds | ~0 (routing shift) | highest: $\frac{n}{n-1}$ capacity + write conflicts |

```mermaid
flowchart LR
    U["Users"] --> GDNS["Global DNS / anycast<br/>health-checked routing"]
    GDNS --> R1["Region A: full stack<br/>serves 50%"]
    GDNS --> R2["Region B: full stack<br/>serves 50%"]
    R1 <-->|"async replication<br/>RPO = lag"| R2
```

Active-active needs headroom for the other region's traffic (static stability again) and a
write-conflict strategy (single writer per key, CRDTs or cross-region consensus,
[`../consensus/`](../consensus/)). Failover is the riskiest operation you own: if you have never
done it, you do not have it.

**Chaos engineering** is running controlled experiments in production to find weaknesses before
they find you: define the steady state (e.g. successful checkouts per minute), hypothesise it
survives a fault, inject the fault (kill instances, add latency, drop a dependency, evacuate a
region), keep the blast radius small, and automate. Netflix built Chaos Monkey (randomly
terminating production instances during business hours, so every service had to tolerate it) and
later region-evacuation exercises. **Game days** are scheduled, human-run versions: the team
breaks something on purpose and practises detection, communication and recovery; Google runs a
company-wide disaster recovery testing programme (DiRT). The most valuable output of both is
rarely "the system survived"; it is the broken runbook, the missing alert and the hidden
dependency they reveal (see [`../observability/`](../observability/) for incident response).

## 16. Case studies

### AWS: retries, jitter and load shedding as a discipline

- **Context:** AWS services call each other in deep chains and every AWS SDK retries.
- **Problem:** retries from many clients synchronise after a blip, and retries at every layer
  multiply load exactly when a service is struggling; an overloaded service's latency passes its
  clients' timeouts and it ends up doing only useless work.
- **What they did:** exponential backoff with jitter in the SDKs (section 3), retrying at a single
  layer, client-side retry quotas (a token bucket that retries drain and successes refill, like
  `RetryBudget`), timeouts derived from downstream latency percentiles (section 2), and server-side
  load shedding that measures goodput rather than throughput, rejects cheaply and early, and
  prioritises (section 6). Toy versions: `backoff`, `simulate_contention`, and `shed` in
  `metastable.hpp`.
- **Trade-off / what it cost:** rejected requests and longer client-visible latency during
  overload; tuning work per service; capacity kept in reserve.
- **Lesson for your interviews:** "Retries are a load multiplier: jitter them, budget them,
  retry at one layer, and make the server reject early when it cannot answer in time."
- **Source:** Marc Brooker, *Exponential Backoff And Jitter*, AWS Architecture Blog, 2015;
  Marc Brooker, *Timeouts, retries, and backoff with jitter*, and David Yanacek, *Using load
  shedding to avoid overload*, Amazon Builders' Library, 2019.

### AWS Route 53: shuffle sharding

- **Context:** a DNS service hosting a very large number of customer domains, a natural
  target for DDoS floods aimed at one customer.
- **Problem:** an attack on (or a poison request from) one domain must not take down the name
  servers that everyone else's domains depend on.
- **What they did:** each hosted zone is served by its own shuffle shard of 4 name servers out of a
  pool of 2,048 virtual name servers; resolvers retry the other servers in the set. A flood against
  one domain saturates only its 4, and $\binom{2048}{4} \approx 7.3 \times 10^{11}$ shards make a
  full overlap with another customer vanishingly rare (section 14, `shuffle_sharding.hpp`).
- **Trade-off / what it cost:** more customers are partially affected by any single failure;
  clients must retry across the shard; routing and capacity planning get more complex.
- **Lesson for your interviews:** "Cells bound the blast radius to k/n; shuffle sharding bounds
  the chance of a *full* outage for another tenant to 1/C(n,k)."
- **Source:** Colm MacCárthaigh, *Workload isolation using shuffle-sharding*, Amazon
  Builders' Library, 2019.

### Google: handling overload and cascading failures

- **Context:** Google's production services, where one backend serves many client jobs.
- **Problem:** backends spent significant CPU rejecting requests; retries and slow paths turned
  local overload into cascading failures across services.
- **What they did:** client-side adaptive throttling with
  $p = \max(0, (\text{requests} - K \cdot \text{accepts})/(\text{requests} + 1))$, $K = 2$
  (`AdaptiveThrottle`); request criticality levels shed from the bottom; per-request retry limit
  of 3 and a per-client retry ratio below 10%; deadline propagation; utilisation-based admission
  control rather than QPS limits (sections 2, 3, 6).
- **Trade-off / what it cost:** some requests are rejected locally even when the backend might
  have had capacity; every client library must implement the same rules.
- **Lesson for your interviews:** "Make the client stop sending what the backend will reject,
  using only locally observed accept rates: no coordination needed."
- **Source:** Alejandro Forero Cuervo, *Handling Overload*, and Mike Ulrich, *Addressing
  Cascading Failures*, in *Site Reliability Engineering* (Google, O'Reilly 2016).

### Netflix: Hystrix and Chaos Monkey

- **Context:** the Netflix streaming service, a large microservice architecture on AWS.
- **Problem:** with dozens of dependencies per request, one slow dependency could exhaust the
  threads of the API tier and take everything down; and failures in the cloud were frequent.
- **What they did:** Hystrix (open-sourced 2012): a timeout, a circuit breaker, a per-dependency
  thread-pool bulkhead and a fallback around every remote call (sections 4, 5, 12). Chaos Monkey
  (in use by 2010, described in the 2011 "Simian Army" post) terminated production instances at
  random so that every team built for instance failure. Later Netflix put Hystrix into
  maintenance mode (2018) and moved towards adaptive concurrency limits that react to measured
  latency.
- **Trade-off / what it cost:** thread hand-offs and per-dependency tuning; static thresholds
  that needed constant re-tuning (the reason for the move to adaptive limits).
- **Lesson for your interviews:** "Isolate every dependency, assume it fails, and prove it by
  breaking it in production on purpose."
- **Source:** Netflix Technology Blog, *Introducing Hystrix for Resilience Engineering* (2012)
  and *The Netflix Simian Army* (2011); Hystrix GitHub README (maintenance-mode notice, 2018).

### Stripe: four kinds of limiters

- **Context:** a payments API where a single misbehaving integration can flood shared
  infrastructure.
- **Problem:** protect the API from both individual users and global overload while keeping
  the most important traffic (payments) flowing.
- **What they did:** four mechanisms: a per-user request-rate limiter (token bucket), a
  per-user concurrent-requests limiter, a fleet-usage load shedder that reserves capacity for
  critical requests, and a worker-utilisation load shedder that sheds traffic by priority
  class when workers are saturated. Built on Redis (sections 6, 8, 9).
- **Trade-off / what it cost:** a dependency on Redis in the request path; legitimate bursts
  sometimes limited; rolling out "dark" first to measure what would have been limited.
- **Lesson for your interviews:** "Rate limits protect you from one client; load shedders
  protect you from all of them; you need both, plus priorities."
- **Source:** Paul Tarjan, *Scaling your API with rate limiters*, Stripe blog, 2017.

### AWS us-east-1, December 7, 2021: congestion that would not clear

- **Context:** AWS's internal network in us-east-1, which hosts foundational internal
  services (monitoring, DNS, authorisation, parts of EC2's control plane).
- **Problem:** an automated activity to scale capacity of a service on the main AWS network
  triggered unexpected behaviour from a large number of clients on the internal network: a surge
  of connection activity overwhelmed the devices between the two networks. Rising latency and
  errors caused more connection attempts and retries, which sustained the congestion; AWS wrote
  that a latent issue prevented clients from backing off as designed. Internal monitoring was
  impaired too, slowing diagnosis; the impact lasted many hours.
- **What they did:** engineers moved internal DNS traffic off the congested path and worked
  through other remediations to reduce load; afterwards they disabled the triggering scaling
  activity, fixed the client back-off behaviour and added network-level protections.
- **Trade-off / what it cost:** hours of degraded EC2 APIs, Lambda, Connect and many customer
  workloads; the status dashboard itself was hard to update.
- **Lesson for your interviews:** "A metastable failure: a trigger plus retries that outlived
  it. Back-off logic that is not exercised under real congestion is back-off logic you don't have."
- **Source:** *Summary of the AWS Service Event in the Northern Virginia (US-EAST-1) Region*,
  AWS, December 2021.
- **Full analysis:** [`case_studies/postmortems.md`, incident 17](../case_studies/postmortems.md#17-aws-network-congestion-sustained-by-retries-2021-12-07): timeline, contributing factors and every fix.

### Facebook, October 4, 2021: health checks that withdrew everything

- **Context:** Facebook's global backbone connecting its data centres, and its edge DNS servers.
- **Problem:** during routine maintenance a command meant to assess backbone capacity
  unintentionally disconnected all backbone links; an audit tool that should have blocked it had
  a bug. The DNS servers, seeing they could no longer reach the data centres, withdrew their BGP
  advertisements by design, so facebook.com stopped resolving worldwide. Remote tools were down
  with it; engineers needed physical access to data centres. Facebook, Instagram and WhatsApp
  were unavailable for roughly six hours.
- **What they did:** restored the backbone on site, then brought services back gradually,
  because switching everything on at once risked power surges and cache-cold overload; they had
  rehearsed such "storm" drills.
- **Trade-off / what it cost:** a health-check design that is correct for one bad data centre
  turned a backbone failure into a total one (section 12); out-of-band access had to be physical.
- **Lesson for your interviews:** "Automated health-based withdrawal must not be able to remove
  100% of capacity; and recovery from total failure needs its own load management."
- **Source:** Santosh Janardhan, *More details about the October 4 outage*, Engineering at Meta,
  October 2021.
- **Full analysis:** [`case_studies/postmortems.md`, incident 15](../case_studies/postmortems.md#15-facebook-backbone-down-dns-withdrawn-doors-locked-2021-10-04): timeline, contributing factors and every fix.

### Metastable failures (HotOS 2021)

- **Context:** a paper by Bronson, Aghayev, Charapko and Zhu that collects failure reports from
  large operators and gives them a common model.
- **Problem:** many outages persist after their trigger is removed; teams fix the trigger and
  are surprised the system does not recover.
- **What they did:** defined the stable / vulnerable / metastable states, triggers and sustaining
  effects (retries, cache loss, slow error paths), and argued for designing systems whose work per
  request does not grow under overload (section 7, `metastable.hpp`).
- **Trade-off / what it cost:** the fixes (retry budgets, shedding, LIFO) reject or delay
  some work in the good state to stay recoverable in the bad one.
- **Lesson for your interviews:** "Ask what happens after the spike is gone: does the system
  come back by itself? Load-test past capacity and then drop the load."
- **Source:** Nathan Bronson, Abutalib Aghayev, Aleksey Charapko, Timothy Zhu, *Metastable
  Failures in Distributed Systems*, HotOS 2021.

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Retries | adds retries with exponential backoff | jitter, one retry layer, idempotency keys | retry budgets as a fleet-wide policy in the shared client library; amplification math in design reviews |
| Overload | autoscaling and a rate limit | admission control, deadlines, priorities | designs for goodput under 3x overload; load-tests past capacity *and back down* to prove no metastability |
| Isolation | timeouts and a circuit breaker | bulkheads per dependency, per-tenant quotas | cells and shuffle sharding with a blast-radius target ("one failure ≤ 5% of customers") |
| Change | CI and a canary | waves, automated rollback, flags | change management as the main reliability lever; config pushes go through the same pipeline |
| Cost | "add replicas" | sizes headroom for one AZ loss | prices each nine: N/(N−1) capacity, idle DR, engineering time vs revenue at risk |

- **The question behind the question.** "Design a rate limiter" is really "where does this
  protection live, what happens when *it* fails (fail open or closed), and how wrong may it be?"
  State the promise (token bucket: $b + r d$; sliding log: exact) before the algorithm.
- **Reliability mechanisms amplify the biggest outages**: retries sustained the AWS 2021 event,
  health-based withdrawal made Facebook's 2021 backbone failure total, and retries are the
  classic sustaining effect in the metastable paper. Every automated reaction needs a rate limit
  on itself and a manual kill switch.
- **Price the nines.** Going from 99.9% to 99.99% removes ~7.9 hours of downtime a year. Static
  stability over 3 AZs costs +50% capacity; on a \$2M/year fleet that is \$1M/year. Worth it if an
  hour of downtime costs more than ~\$130k (\$1M ÷ 7.9 h); not for an internal tool.
- **How it ages.** Hand-tuned thresholds (breaker 50%, limit 100/s) rot as traffic grows; in
  three years prefer adaptive mechanisms (concurrency limits, adaptive throttling, budgets) that
  read the system's own signals, and put them in the shared client/server framework so 500
  services get them by default instead of 500 teams re-implementing them.
- **Blast radius is an organisational property.** Cells only help if deploys, config and on-call
  respect cell boundaries. A global config service that every cell reads is one cell.
- **Migration path.** Add the cheap global defaults first (timeouts everywhere, jittered retries
  in the client library, 429/503 handling), then load shedding at the busiest tier, then cells
  for the largest multi-tenant system. Measure each with game days, not with design docs (see
  [`../principal/`](../principal/)).

## 18. Practical tips, debugging and common interview mistakes

- **p99 doubled after a deploy, error rate flat:** look for retries (attempts per request
  rising), a timeout set too low (timeouts → retries → load), or a dependency whose own p99 moved.
  Always graph *attempts* and *first-attempt failures* separately from user-visible errors.
- **Utilisation 100%, goodput ~0, trigger gone:** you are metastable (section 7). Cut load below
  capacity at the edge, disable retries, drain queues, then ramp traffic back.
- **A burst of 502s or connection resets on every deploy:** the instance stops accepting before
  the load balancer stops routing to it, or keep-alive connections outlive it. Check the order
  readiness fail → preStop → SIGTERM → drain → exit, and compare the preStop delay with the
  slowest balancer's propagation (section 13).
- **"We have a circuit breaker"** is not an answer: say what trips it, what the caller does when
  it is open, and why it will not flap.
- **Rate limits that never fire are untested**; rate limits that fire constantly are capacity
  problems. Alert on both.
- **Mistakes in interviews:** retries without idempotency; "just autoscale" (scaling takes
  minutes, overload takes seconds, and the control plane may be the thing that is down); a
  queue as a fix for overload (it only converts errors into latency); a rate limiter with no
  answer for "what if Redis is down"; health checks that check dependencies; forgetting that the
  limiter itself must handle peak load.

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Convert 99.9%, 99.99% and 99.999% into downtime per year and per month.
   <details><summary>Answer</summary>

   $(1 - A) \times 525{,}600$ min/yr: 8.76 h/yr (43.2 min per 30 days), 52.6 min/yr (4.3 min), 5.26
   min/yr (26 s). Four nines leaves no time for a human in the loop.

   **Follow-up:** Your SLO is 99.9% of requests, not of minutes. What changes? — Budget becomes 1
   failed request in 1,000, so a 10-minute total outage at peak can burn more budget than an hour at
   3 a.m., and a 2% error rate for a day costs as much as a 29-minute full outage (2% × 1,440
   minutes = 28.8, at average traffic). Request-based SLOs weight failures by traffic, which is
   closer to user pain.

   </details>
2. [Senior] Ten services in series, each 99.9%: what is the end-to-end availability? Two independent 99% replicas?
   <details><summary>Answer</summary>

   $0.999^{10} \approx 0.990$ (99.0%); $1 - 0.01^2 = 0.9999$ (99.99%). Series multiplies
   availabilities, parallel multiplies failure probabilities, but only if failures are independent;
   correlated failures (shared deploys, config, retry storms) break the parallel formula.

   **Follow-up:** The two replicas share a config push pipeline. Re-estimate. — Add a
   common-cause term: P(both down) ≈ 0.01^2 + c, where c is the fraction of time a shared cause
   (a bad push) takes both down. Once c exceeds 0.0001, about 4 minutes a month, it dominates
   the double failure. Stagger pushes so one bad push hits one replica.

   </details>
3. [Senior] What is a gray failure? Give two examples and how you would detect them.
   <details><summary>Answer</summary>

   Broken for users but healthy to the failure detector: a node that passes a 1-ms health check
   but takes 30 s per real request; 2% packet loss on one NIC. Detect from the client's side:
   per-host error rate and latency as observed by callers, outlier ejection.

   **Follow-up:** How would you alert on a gray failure without paging on every slow request? —
   Compare each host with its peers: alert when one host's error rate or p99 is an outlier
   against the fleet median for several minutes, from the callers' metrics. Automate the
   response (outlier ejection with a cap on how many hosts may be ejected) and page only when
   the cap is hit.

   </details>
4. [Senior] How do you choose a timeout? Why propagate deadlines instead of per-hop timeouts?
   <details><summary>Answer</summary>

   From the dependency's healthy latency distribution: e.g. p99.9 plus headroom, accepting ~0.1%
   false timeouts. Per-hop timeouts let inner layers keep working after the client gave up; an
   absolute deadline (sent as remaining time) lets every hop refuse doomed work, which is what
   prevents waste under overload.

   **Follow-up:** The deadline has 20 ms left when the request reaches the database. What should
   the service do? — Compare it with the expected latency of the next step: if p50 of the query
   exceeds the remaining budget, fail fast (or serve a cached or degraded answer) instead of
   starting work that will be thrown away. Record deadline-exceeded-before-start separately: it
   measures how much upstream latency eats your budget.

   </details>
5. [Senior] When is it safe to retry, and which errors should never be retried?
   <details><summary>Answer</summary>

   When the operation is idempotent (or carries an idempotency key) and the error is transient
   (timeout, 503, connection reset, 429 after `Retry-After`). Never retry 400/401/403/404 or
   validation errors: they fail the same way.

   **Follow-up:** A non-idempotent payment call times out. Retry or not? — Not blindly: the
   charge may have happened. Retry with the same idempotency key so the server deduplicates, or
   query the operation's status by that key first; without a key, surface "unknown" and
   reconcile later rather than risk a double charge.

   </details>
6. [Senior] Derive the success probability and expected load of k attempts with independent failure probability p.
   <details><summary>Answer</summary>

   Success $1 - p^k$; attempts $\sum_{i=0}^{k-1} p^i = (1 - p^k)/(1 - p)$. At $p = 0.01$, $k = 2$:
   99.99% for 1.01x load. At $p = 1$ (service down): $k$ times the load for nothing.

   **Follow-up:** Failures are correlated: p is 0.01 normally but 0.5 during incidents. Is k = 3
   still cheap? — Normally it costs about 1.01x; during an incident it costs 1.75x exactly when
   the service is weakest, and the success gain is small because failures are not independent.
   That is why retries need a budget that caps the incident-time multiplier.

   </details>
7. [Senior] Why does exponential backoff without jitter not fix a retry storm?
   <details><summary>Answer</summary>

   Clients that failed together wait the same time and return together: the herd moves, it does
   not spread. In `simulate_contention` exponential backoff did 1,050 calls, exactly as many as
   constant backoff, just over 110 s; full jitter did 419 and finished in 0.37 s.

   **Follow-up:** You add jitter, yet the herd re-forms one hour later. Why? — Something else
   synchronises clients: a cron at the top of the hour, cache TTLs set at the same time, or
   certificate and token expiry. Jitter those schedules too (TTL + random, cron with a per-host
   offset), not just retry delays.

   </details>
8. [Senior] Compare full, equal and decorrelated jitter.
   <details><summary>Answer</summary>

   Full: uniform(0, exp), most spread, least work. Equal: exp/2 + uniform(0, exp/2), guarantees a
   minimum wait, slightly more work. Decorrelated: min(cap, uniform(base, 3 × previous)), grows
   from the previous sleep rather than the attempt number. Any of them beats none; full is the
   simple default.

   **Follow-up:** Which jitter would you pick for a client that retries for hours, and why? —
   Full or decorrelated jitter with a cap and a total retry deadline; decorrelated growth
   spreads long-running retriers without tracking the attempt number. Add a budget or circuit
   breaker so hours of retries cannot become sustained load.

   </details>
9. [Staff] A request goes through 5 layers and each retries 3 times. The bottom is down. What load does it see, and how do you fix it?
   <details><summary>Answer</summary>

   $3^5 = 243$ calls per user request (measured exactly by `stack_amplification`). Fix: retry at one
   layer only (3x), or a retry budget per layer (10% gives at most $1.1^5 \approx 1.6$ times the
   load, plus a small floor), and fail fast inside.

   **Follow-up:** The edge retries, and so does the service mesh sidecar by default. What now? —
   Two retrying layers multiply again (3 x 3 = 9 attempts against a dead backend). Turn retries
   off in the mesh for that route or give it a budget, and propagate a header telling inner
   layers "already retried" so only one layer retries.

   </details>
10. [Staff] How does a retry budget work and what guarantee does it give?
    <details><summary>Answer</summary>

    Each first attempt deposits `ratio` tokens, each retry spends one; so retries are at most
    initial + ratio × requests, and the load is at most (1 + ratio) × requests plus a floor. It is
    irrelevant when the dependency is healthy and caps amplification when it is down.

    **Follow-up:** Many clients each hold a small budget. Is the fleet-wide load still bounded?
    — Per client, retries are at most ratio x requests plus its initial tokens, so the fleet
    sees at most (1 + ratio) x demand plus clients x initial tokens. With 10,000 clients the
    floor dominates, so keep the initial token count small or share the budget per host.

    </details>
11. [Senior] Describe the circuit breaker state machine and three tuning decisions.
    <details><summary>Answer</summary>

    Closed → open when the failure rate over a window passes a threshold (with a minimum number
    of calls); open fails fast for a cool-down; half-open lets a few probes through; success
    closes, failure re-opens. Decisions: window type (count vs time) and `min_calls`, what counts
    as failure (not 4xx), scope (per host vs per service) and the fallback when open.

    **Follow-up:** Your breaker flaps open and closed every few seconds. What do you change? —
    Raise `min_calls`, widen the window or switch to a time-based window so a few failures
    cannot trip it, require several successful probes to close, and grow the open duration with
    consecutive trips. Also check whether the breaker counts client errors or timeouts set too
    low as failures.

    </details>
12. [Senior] What does a bulkhead protect against, and how do you size it?
    <details><summary>Answer</summary>

    One dependency exhausting a shared resource (threads, connections). Size by Little's law:
    rate × p99 latency + headroom. In `simulate_bulkhead` a 10-thread bulkhead for a hung
    dependency kept the healthy endpoint at 100% success instead of 70%.

    **Follow-up:** Every tenant calls the same dependency, and one tenant's batch import now
    fills the shared request queue, so per-dependency bulkheads do not help. What do you add,
    and what does it guarantee? — A queue per tenant served by deficit round robin (section 6):
    max-min fairness, and two backlogged tenants' service never differs by more than quantum +
    2 x max request cost. In `simulate_tenants` quiet tenants go from 23-25% of their demand
    with a shared FIFO to 100% (p99 95 ms) while the flooder gets what is left; add per-tenant
    rate limits so the flooder cannot exhaust what sits behind the queue.

    </details>
13. [Staff] Explain congestion collapse with numbers.
    <details><summary>Answer</summary>

    Past capacity the FIFO queue grows until queueing delay exceeds the client timeout; then every
    reply is late and goodput falls to zero while the server is 100% busy. In `goodput_curve`
    (capacity 100/s, 1-s timeout) goodput is 99.9 at 100/s offered, 3 at 110/s and 0 at 120/s.

    **Follow-up:** Autoscaling adds servers 3 minutes into the collapse. Does goodput recover? —
    Not by itself: the queue is already older than the timeout, so new capacity first serves
    dead requests, and retries grow demand further. You must drop the stale queue or shed until
    the queue delay is below the timeout; then the extra capacity helps.

    </details>
14. [Staff] List four load-shedding techniques in the order a request meets them.
    <details><summary>Answer</summary>

    Client-side throttling (don't send what will be rejected), admission control at the door
    (queue delay or concurrency over a limit → 503), dropping expired work at dequeue (deadline),
    serving newest first (adaptive LIFO) / CoDel. Plus priorities so sheddable traffic goes first.

    **Follow-up:** Shedding works, but the shed responses cost almost as much CPU as serving.
    Now what? — Reject earlier and cheaper: at the load balancer or in the client (adaptive
    throttling), before TLS and parsing where possible, with a concurrency limit at the door. If
    rejection still costs too much, the backend needs more capacity or cheaper requests.

    </details>
15. [Staff] Write Google's client-side adaptive throttling formula and explain K.
    <details><summary>Answer</summary>

    $p = \max(0, (\text{requests} - K \cdot \text{accepts})/(\text{requests} + 1))$ over the last
    two minutes. The backend sees about $K$ × what it accepts: $K = 2$ wastes some backend work on
    rejections but detects recovery quickly; $K \to 1$ is aggressive. Measured: 400/s demand,
    100/s capacity → 197/s reach the backend with $K = 2$.

    **Follow-up:** One client sees only 1% of the backend's traffic. Does its throttle still
    work? — Yes, it uses only its own requests and accepts, so it needs no coordination; but
    with low traffic its two-minute window is noisy and it reacts slowly. Low-volume clients
    lean on the backend's own shedding.

    </details>
16. [Staff] What is a metastable failure? Give the trigger, the sustaining effect and the way out.
    <details><summary>Answer</summary>

    A bad state that persists after its trigger is gone. Trigger: e.g. a 10-s capacity drop.
    Sustaining effect: timeouts → retries → 4x load → longer queues. Way out: reduce load below
    capacity (disable retries, shed at the edge, drop queues), then ramp up. Prevention: retry
    budgets, deadlines, bounded queues, shedding; in `metastable.hpp` each one recovers while the
    unmitigated system stays at 0 goodput for the remaining 90 s.

    **Follow-up:** You disable retries and the system recovers. How do you turn them back on
    safely? — Gradually and bounded: re-enable with a retry budget (e.g. 10%) and jitter, ramp
    traffic in steps while watching goodput and queue age, and keep the kill switch within
    reach. Then load-test past capacity and back down to prove the system returns to its stable
    state.

    </details>
17. [Senior] Token bucket vs sliding log: what does each promise?
    <details><summary>Answer</summary>

    Token bucket (rate r, burst b): any interval of length d admits at most $b + r d$, so a 1-s
    window can see ~2N (measured 1.87x). Sliding log: at most N in any window of length W,
    exactly, at the cost of storing N timestamps per key.

    **Follow-up:** Which one would you put in front of a login endpoint, and why? — A sliding
    log (or a short-window exact counter) per account and per IP: the limit is small (5 attempts
    per 15 minutes), so storing timestamps is cheap, and bursts must not slip through. A token
    bucket would allow b attempts at once.

    </details>
18. [Staff] Why is GCRA equivalent to a token bucket, and why do Redis limiters like it?
    <details><summary>Answer</summary>

    Tokens $= b - (\max(\text{TAT}, t) - t)/T$, so "tokens ≥ 1" is the same condition as
    $\max(\text{TAT}, t) + T - t \le bT$. One timestamp per key (8 bytes), one atomic
    read-compare-write in a Lua script, no refill loop. The check shows identical decisions on
    12,000 requests in exact arithmetic.

    **Follow-up:** How does GCRA behave when clocks differ across the gateways that share the
    key? — TAT is computed from the caller's clock, so skew shifts decisions: a fast gateway
    sees more elapsed time and admits early. Use the store's clock (Redis `TIME` inside the Lua
    script) so every decision uses one time source.

    </details>
19. [Senior] Show the fixed-window boundary problem and how the sliding window counter fixes most of it.
    <details><summary>Answer</summary>

    N requests at the end of one window and N at the start of the next: 2N in milliseconds.
    The counter estimates prev × (1 − f) + curr, so right after the boundary the previous window
    still counts almost fully. Bound: $N + \text{prev} \cdot f$; exact if traffic was even.

    **Follow-up:** How bad can the sliding window counter get on adversarial traffic? — Its
    bound is N + prev x f, which approaches 2N: N requests just before a boundary then a steady
    stream lets it admit 1.99N in one window (the check's ramp attack). For limits an attacker
    must not exceed, use a sliding log or halve the limit.

    </details>
20. [Staff] Design rate limiting for 10 gateways sharing a 100 req/s per-key limit. What are your options?
    <details><summary>Answer</summary>

    Central Redis + Lua (exact, +1 round trip per request, hot keys, decide fail-open vs closed);
    static split (no coordination, under-admits with skew: 75% in the sim); local counters synced
    every S (overshoot ≈ demand × S: 1.27x at S = 100 ms and 300/s). Hybrid: exact for low-volume
    sensitive limits, synced for high volume, limit lowered to absorb overshoot.

    **Follow-up:** The shared Redis behind the limiter goes down. What happens, per limit? —
    Decide in advance: API quotas fail open (fall back to local per-node limits of limit /
    nodes), abuse and security limits fail closed. Bound the open period with an alert, and keep
    the limiter's own timeout tiny so Redis latency never becomes request latency.

    </details>
21. [Staff] What are hedged requests, what do they cost, and when should you not hedge?
    <details><summary>Answer</summary>

    Send a second copy after the p95 and take the first reply: in the sim p99 fell from 323 ms to
    27.7 ms for 5% extra load. Don't hedge non-idempotent writes or overload-induced slowness
    (it adds load); cap hedges with a budget; cancel the loser (tied requests).

    **Follow-up:** The service is slow because it is overloaded, not because of variance. What
    do hedges do? — They add load exactly when capacity is short and can push it into collapse.
    Disable hedging when queueing delay or error rates rise (a hedge budget does this), and
    treat the overload with shedding and capacity.

    </details>
22. [Senior] Liveness vs readiness, shallow vs deep: what can go wrong with a deep liveness check?
    <details><summary>Answer</summary>

    Liveness failure restarts the process; readiness failure removes it from rotation. A deep
    liveness check fails on every instance when a shared dependency fails, so the orchestrator
    restarts the whole fleet (cold caches, connection storms) without fixing anything. Keep
    liveness local; let the load balancer fail open if all targets look unhealthy.

    **Follow-up:** Readiness is local-only, but a dependency is down and every request fails.
    Should readiness fail? — If every instance would fail it identically, removing them all
    helps nobody; keep them in rotation and fail fast or degrade. Fail readiness only for what
    is wrong with this instance, and let the load balancer fail open if every target looks
    unhealthy.

    </details>
23. [Staff] Compute the blast radius of a poison customer with 100 workers and shards of 5, for cells and shuffle sharding.
    <details><summary>Answer</summary>

    Cells: the poison cell's customers, $k/n = 5/100$, i.e. 5%. Shuffle: fully down only if all 5
    workers coincide, $1/\binom{100}{5} = 1.3 \times 10^{-8}$; partially affected (at least one
    shared worker) $1 - \binom{95}{5}/\binom{100}{5} = 0.23$, i.e. 23%, which must be absorbed by
    retries within the shard.

    **Follow-up:** Customers on shuffle shards retry within their shard. What if the poison
    request follows them? — If the client retries the same poison request on each of its k
    workers, it kills all k: shuffle sharding then protects other tenants but not the poisoner.
    Add per-request quarantine (stop retrying a request that crashed a worker) so the blast
    radius stays one worker.

    </details>
24. [Staff] Your service drains in-flight requests on SIGTERM, yet every deploy still produces a few
    seconds of 502s. Why, and how do you fix it?
    <details><summary>Answer</summary>

    The load balancer learns about the termination later than the process does, so requests keep
    arriving after the instance stopped accepting: "drain only" refused 302.6 requests per rolling
    deploy in `draining.cpp` (1%), all of them during the 1-3 s propagation delay. Go lame duck:
    fail readiness, keep serving for a preStop delay longer than the slowest propagation, then stop
    accepting, close keep-alive connections (`Connection: close`, HTTP/2 `GOAWAY`), drain, and exit
    before a grace period sized above preStop plus the longest request: zero failures. Let the
    balancer retry refused connections as defence in depth.

    **Follow-up:** Some requests are WebSocket streams that last hours. What does a deploy do to
    them? — No grace period can wait for them, so design the disconnect: send a close or
    reconnect hint at the end of preStop, have clients reconnect with jitter to another instance
    and resume from a cursor, and spread the reconnections so one deploy is not a reconnect
    storm.

    </details>
25. [Principal] You run in 3 AZs at 80% utilisation. Is that statically stable? What do you change and what does it cost?
    <details><summary>Answer</summary>

    No: losing one AZ puts 80% × 3/2 = 120% of the load on the remaining capacity. You need each AZ
    at ≤ 67% ($n/(n-1) = 1.5$ times peak in total), i.e. ~20% more servers, or a fourth AZ ($4/3$, ≤
    75%), or pre-agreed shedding of low-priority traffic during an AZ loss. Do not rely on
    auto-scaling during the event; the control plane is likely impaired.

    **Follow-up:** Adding the fourth AZ costs more than finance will approve. What else can you
    offer? — Shed by priority during an AZ loss: if 20% of traffic is deferrable (batch,
    prefetch, recommendations), 80% x 1.5 = 120% becomes 96% of survivor capacity. Make that a
    pre-agreed, tested switch, and state the residual risk in the design.

    </details>
26. [Principal] Your company had three outages this year, all retry storms in different teams. What do you do?
    <details><summary>Answer</summary>

    Fix it once in the platform: a shared client library with jittered backoff, a retry budget,
    deadline propagation and attempt metrics on by default; server-side admission control in the
    shared framework; a load test that goes past capacity and back as a release gate; a fleet-wide
    kill switch for retries. Track adoption, not just the design doc.

    **Follow-up:** Two teams refuse the shared client library. What do you do? — Find out why
    (latency, language, a missing feature) and fix the library if they are right; otherwise
    enforce the behaviour at a layer they cannot skip, such as mesh retry budgets, server-side
    admission control and a fleet-wide retry kill switch. Track retry amplification per service
    on a dashboard everyone sees.

    </details>
27. [Principal] Every deploy causes a small burst of errors, and leadership proposes deploying half as often.
    What do you recommend?
    <details><summary>Answer</summary>

    Keep the frequency and fix the blip: it is a shutdown or startup bug, not a cost of deploying.
    Fewer deploys means larger batches of change per deploy, which are riskier and harder to roll
    back. DORA's State of DevOps research has repeatedly found that teams deploying more often also
    have lower change failure rates, but that is a correlation (good teams may do both): the direct
    argument is that each deploy changes less. Measure error-budget burn per deploy as an SLI, make
    instances go lame duck before stopping and become ready only after warm-up, surge instead of
    shrinking, and gate rollouts on automated canary analysis.

    **Follow-up:** Which reliability metric would you show leadership for deploys? — Change
    failure rate and error-budget burn per deploy (errors attributable to the rollout window),
    next to deploy frequency and lead time. Together they show that deploying more often is safe
    only while each deploy stays cheap in budget.

    </details>
28. [Principal] You must take a service from 99.9% to 99.99%. Where does the first quarter's effort go?
    <details><summary>Answer</summary>

    The budget falls from 43 to 4.3 minutes a month, so first classify the last year's downtime by
    cause and by minutes to detect, decide and recover. Most of it is usually change (section 13),
    so invest in safer change (canaries, automated rollback, graceful deploys), then remove humans
    from the recovery loop (automated failover, pre-built kill switches), then dependency hygiene
    (timeouts, retry budgets, bulkheads), and only then capacity for static stability across AZs
    (+50% for 3 AZs). Price it against the revenue at risk (section 17) and say no if the extra
    nine does not pay.

    **Follow-up:** Halfway through, the data shows most downtime comes from one shared
    dependency you do not own. Now what? — Negotiate an SLO with that team and measure it from
    your side; meanwhile reduce your dependence on it (caching with stale-if-error, static
    stability on last known good data, a degraded mode). If its availability caps yours below
    the target, the target changes or the dependency does, and that is the escalation.

    </details>

## 20. Exercises

1. **Break the sliding window counter.** In `SlidingWindowCounter::estimate`, replace
   `prev * (1 - f)` with `prev * 0` (forget the previous window). Predict which checks fail and what
   the boundary attack now admits, then confirm.

   <details><summary>Observed</summary>

   All four lines of check section 5 fail: "every admitted request: count in (t-W, t] <= N +
   prev * f" (worst window 2.00 x N), "boundary attack: holds the line where fixed window
   doubled" (it now admits 200, 2N, like a fixed window), "bursty trace: decisions differ from
   exact log on < 5% of requests" (20.13% of 3,288 instead of 4%) and "ramp attack: within N +
   prev * f" (200 in a 1-s window).

   </details>

2. **Break the breaker.** In `CircuitBreaker::record`, make a half-open failure do nothing (`return`
   instead of `move(now, Open)`). Which scripted transitions change in check section 11, and why
   does `simulate_breaker` now never close again after the dependency recovers?

   <details><summary>Observed</summary>

   Both scripted lines of check section 11 fail: "transitions on a scripted sequence" now reads
   `open@9.0 -> half_open@14.5 -> closed@20.3` (the probe failure at 14.8 no longer re-opens it, and
   later successes close it), and "allow() answers" changes because the breaker stays half-open
   instead of failing fast. In `simulate_breaker` all three probes fail during the outage,
   `probes_sent` stays at 3 and `probes_ok` never reaches 3, so the breaker is stuck half-open from
   t = 26 s to the end, rejecting every call: 0 calls reach the healthy dependency after t = 50 s. A
   state machine needs an exit from every state.

   </details>

3. **Remove the jitter.** In `backoff`, make `"full"` return `exp`. Predict which section-8 lines
   fail and which still pass. Then make the retry delay in `metastable.hpp` `0` instead of
   `rng_.uniform(0, 0.01)` and see whether the recovery times change.

   <details><summary>Observed</summary>

   Only "full jitter cuts the peak and the total work" fails (in check section 8): peak 90 retries
   per slot and 1,050 calls finishing at 110.2 s, identical to exponential backoff without jitter.
   The range check still passes, because `exp` lies inside [0, exp]: a range test cannot catch
   missing randomness. The `metastable.hpp` change alters nothing that matters: the five verdicts
   are identical (`none` stuck, the other four recover) and wasted work moves by under 1 s, because
   there the server's queue, not the 10 ms of jitter, spreads the retries.

   </details>

4. **Concurrency limiter.** Add an AIMD concurrency limit to the server in `metastable.hpp`
   (increase the limit by 1 per success under a latency target, halve it on a timeout) as a sixth
   mitigation, and add it to check section 14. Success: it recovers without being told the capacity,
   i.e. goodput in 90-120 s ≥ 95% of the 70 req/s offered (the four current mitigations reach
   70.4-70.8), goodput in 30-60 s ≥ 41 req/s (the retry budget's 41.2; `shed` reaches 69.3), and
   wasted work far below `none`'s 96.8 s (aim ≤ 20 s, like `budget`'s 19.6).
5. **CoDel.** Implement CoDel queue management in `metastable.hpp` (target 5 ms queueing delay,
   interval 100 ms) and compare its goodput curve with `shed` and `lifo` on `goodput_vs_load.svg`.
   Success: goodput ≥ 90 req/s at every load from 100 to 150 req/s (`shed`: 100.2-103.5, `lifo`:
   99.6-100.8; FIFO: 2.9 at 110). Then explain why it falls to about 75 req/s at 300 offered, where
   `shed` still gives 99.2 (hint: how fast does CoDel's drop rate grow, and how many attempts/s
   arrive?).
6. **Priorities.** Give 20% of calls a `critical` flag and make `shed` reject non-critical calls
   first. Success: during the trigger (capacity 40 req/s, demand 70 req/s, of which 14 critical)
   critical goodput ≥ 95% of critical demand (about 13 req/s), while total goodput stays near
   today's 39.5 req/s for `shed`: priorities move the losses, they do not add capacity.
7. **Gossip-synced limiter.** Add a fourth strategy to `simulate_distributed` where nodes
   exchange counts peer-to-peer every S instead of through a store, and add a check that it
   never admits more than `nodes` × limit. Success: at S = 100 ms its overshoot is within 10%
   of `sync`'s (1.27x mean, 1.37x worst one-second window), and you report messages against
   `sync`'s 6,370 store round trips per run: all-to-all gossip among 10 nodes sends 10 × 9 = 90
   messages per round instead of 10 round trips, about 9x the messages for the same staleness,
   in exchange for no shared store to fail.
8. **Retry budget in the storm.** Give each client in `simulate_contention` a shared
   `RetryBudget`. Reference today: 1,050 calls with exponential backoff, 419 with full jitter
   (100 clients, done in 0.37 s). Success: a check that total calls never exceed (1 + ratio) ×
   100 plus the budget's initial tokens, at every ratio; and, for ratios 0.1, 0.5 and 1.0, the
   number of clients that give up and the last completion time, which answer "is there a ratio
   where nobody gives up and calls stay below 200 (2x the clients)?" with numbers.
9. **Hedging budget.** Change `simulate_hedging` so that hedges are allowed only while extra load
   stays under a budget (a token bucket of hedges) and plot p99 vs budget. Reference: hedging at
   the p95 costs 5.0% and gives p99 27.7 ms; at 50 ms, 2.0% and 60.0 ms; none, 323 ms. Success:
   measured extra load ≤ the budget at every point; p99 falls monotonically with the budget and
   reaches 27.7 ms once the budget is ≥ 5% (the unbudgeted p95 hedge); and at a 2% budget you
   report whether the budgeted p95 hedge beats the fixed 50-ms hedge (60.0 ms at the same cost),
   and why.
10. **Keep-alive connections.** In `draining.hpp`, give each client a persistent connection that the
    balancer never re-routes until the client reconnects (every 30 s, or immediately after a
    `GOAWAY`). Measure refused requests per deploy for lame duck without and with a `GOAWAY` sent
    when preStop ends, and add both to check section 16. Reference estimate: without `GOAWAY` a
    connection still has 0-30 s to live when the termination starts, any value equally likely. 25 in
    30 outlive the 5-s preStop, by 12.5 s on average, and the others by 0 s: 25/30 × 12.5 = 10.4 s
    on average. So about 40 req/s × 10.4 s × 4 instances ≈ **1,670** are refused per deploy (today's
    lame duck: 0); with `GOAWAY`: **0**.
11. **Design: a rate-limiting gateway for a public API** with free and paid tiers (10 and
    1,000 req/s per key), 50 edge locations and a 99.99% availability target. Choose algorithms
    per limit, where state lives, fail-open vs closed, headers and how you would roll out a limit
    change. One page, using the templates in [`../principal/`](../principal/).

    Success criteria:
    - Picks an algorithm per limit and states its promise (token bucket: $b + r d$; sliding
      counter: up to ~2N on a ramp; sliding log: exact) and why that promise fits the tier.
    - Quantifies distributed overshoot for the chosen sync interval (limit + demand × S, section
      9) and the counter-store load, within 2x of this reference: a paid key spiking to 3,000
      req/s with S = 100 ms is admitted at about 1,000 + 300 = **1,300 req/s** (1.3x, like the
      measured 1.27x row of section 9); 100,000 active keys each seen at ~5 edges, synced every
      100 ms, is **5M counter updates/s**, batched per edge into 50 × 10 = 500 store requests/s.
    - States fail-open vs fail-closed per limit, and the blast radius when the counter store or
      one edge location is down.
    - Gives \$/month for the counter store with arithmetic (keys x bytes, ops/s per node) and a
      rollout and rollback plan for a limit change (shadow mode, then a few percent of keys).
    - Specifies the response headers (`RateLimit-Policy`, `RateLimit`, `Retry-After`).
12. **Design: make a multi-tenant job scheduler survive a poison tenant.** Choose between cells
    and shuffle sharding, compute the blast radius for your numbers, and describe how deploys,
    the router and noisy-neighbour quotas work
    (compare with [`../interviews/19-job-scheduler.md`](../interviews/19-job-scheduler.md)).

    Success criteria:
    - Blast radius computed both ways for your $n$ and $k$ (cells: $k/n$; shuffle sharding:
      $1/\binom{n}{k}$ fully down and $1 - \binom{n-k}{k}/\binom{n}{k}$ degraded), with numbers;
      reference for 100 workers and shards of 5: cells **5%** of tenants fully down; shuffle
      sharding $1/\binom{100}{5} \approx 1.3 \times 10^{-8}$ fully down and **~23%** sharing at
      least one worker with the poison tenant (README section 14;
      check section 15: 0 down, 0.230 degraded).
    - Names the trade-off: more tenants partially affected vs fewer fully down, and what each
      tenant's retries must do for shuffle sharding to work.
    - A deploy plan that respects the isolation boundary (cell by cell or shard-aware waves) with
      bake times and a rollback trigger.
    - Capacity and \$/month overhead of the isolation (spare workers per cell or shard) with
      arithmetic.
    - Scores >= 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

## 21. Resources

- Marc Brooker, *Exponential Backoff And Jitter*, AWS Architecture Blog (2015), and *Timeouts,
  retries, and backoff with jitter*, Amazon Builders' Library (2019):
  https://aws.amazon.com/builders-library/timeouts-retries-and-backoff-with-jitter/
- David Yanacek, *Using load shedding to avoid overload*, Amazon Builders' Library (2019):
  https://aws.amazon.com/builders-library/using-load-shedding-to-avoid-overload/
- Colm MacCárthaigh, *Workload isolation using shuffle-sharding*, Amazon Builders' Library:
  https://aws.amazon.com/builders-library/workload-isolation-using-shuffle-sharding/
- Becky Weiss and Mike Furr, *Static stability using Availability Zones*; David Yanacek,
  *Implementing health checks*; Jacob Gabrielson, *Avoiding fallback in distributed systems*,
  all Amazon Builders' Library: https://aws.amazon.com/builders-library/
- Beyer, Jones, Petoff, Murphy (eds.), *Site Reliability Engineering*, O'Reilly (2016), chapters
  "Handling Overload" and "Addressing Cascading Failures": https://sre.google/sre-book/table-of-contents/
- Bronson, Aghayev, Charapko, Zhu, *Metastable Failures in Distributed Systems*, HotOS (2021).
- Huang et al., *Gray Failure: The Achilles' Heel of Cloud-Scale Systems*, HotOS (2017).
- Jeffrey Dean and Luiz André Barroso, *The Tail at Scale*, Communications of the ACM (2013).
- Ben Maurer, *Fail at Scale*, ACM Queue (2015) (adaptive LIFO, CoDel at Facebook).
- Kathleen Nichols and Van Jacobson, *Controlling Queue Delay*, ACM Queue (2012) (CoDel).
- M. Shreedhar and George Varghese, *Efficient Fair Queuing using Deficit Round Robin*, SIGCOMM
  (1995); RFC 8290, *The Flow Queue CoDel Packet Scheduler and Active Queue Management
  Algorithm* (2018) (`fq_codel`).
- Michael T. Nygard, *Release It!*, Pragmatic Bookshelf (2007; 2nd ed. 2018) (circuit breakers, bulkheads).
- Paul Tarjan, *Scaling your API with rate limiters*, Stripe blog (2017).
- AWS, *Summary of the AWS Service Event in the Northern Virginia (US-EAST-1) Region* (December 2021).
- Santosh Janardhan, *More details about the October 4 outage*, Engineering at Meta (2021).
- *Principles of Chaos Engineering*: https://principlesofchaos.org/
- Kubernetes documentation, *Pod Lifecycle* (termination, preStop hooks, grace period) and
  *Explore Termination Behavior for Pods And Their Endpoints*: https://kubernetes.io/docs/
- Google SRE book, *Load Balancing in the Datacenter* (lame duck state):
  https://sre.google/sre-book/load-balancing-datacenter/
- RFC 9113, *HTTP/2*, section 6.8 (GOAWAY); IETF httpapi working group, *RateLimit header fields
  for HTTP* (Internet-Draft defining `RateLimit` and `RateLimit-Policy`).
