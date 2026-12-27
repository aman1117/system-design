# Estimation: back-of-the-envelope math, queueing and tail latency

Every system-design answer rests on a handful of numbers: how many requests per second, how many
bytes per day, how busy each machine is, how slow the slowest 1% of requests are, how many nines the
whole thing can promise. This folder builds the tools to get those numbers right from scratch: a
unit-aware estimator that keeps its arithmetic visible, a discrete-event queueing simulator that
verifies M/M/1, M/M/c (Erlang C), M/D/1, M/G/1 (Pollaczek-Khinchine) and Kingman's formula, a
tail-latency lab for fan-out and hedged requests, and an availability/durability calculator checked
against brute force over every component state. It is all plain C++: no queueing library, no
spreadsheet. You see every line, and `estimation_check.cpp` proves every formula in this README
against a simulation.

> **Prerequisite:** high-school maths and basic probability. Some ideas go further: the number $e$
> and its logarithm $\ln$, the exponential distribution, infinite sums, the integral sign, Markov
> chains. Each one is explained in a sentence or two where it is first used, and the
> [math repository](https://github.com/aman1117/math) teaches them from the start. This is the first
> module; later ones build on it: [`../networking/`](../networking/),
> [`../caching/`](../caching/), [`../reliability/`](../reliability/),
> [`../observability/`](../observability/), [`../principal/`](../principal/).
>
> **Used by:** every interview design's "back-of-the-envelope" section, especially
> [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md),
> [`../interviews/05-news-feed.md`](../interviews/05-news-feed.md),
> [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md),
> [`../interviews/10-video-streaming.md`](../interviews/10-video-streaming.md),
> [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md),
> [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md) and
> [`../interviews/25-distributed-cache.md`](../interviews/25-distributed-cache.md).

<!-- maths -->
> **Maths for this module:** [Powers of ten and powers of two](https://github.com/aman1117/math/blob/main/notation/README.md#powers-of-ten-and-powers-of-two) (bytes and requests) · [Rates: amount, time and rate](https://github.com/aman1117/math/blob/main/units/README.md#rates-amount-time-and-rate) (per day to per second) · [Fermi estimates](https://github.com/aman1117/math/blob/main/units/README.md#fermi-estimates) (good guesses) · [Little's law](https://github.com/aman1117/math/blob/main/queueing/README.md#littles-law) (how many at once) · [Why waiting explodes near full load](https://github.com/aman1117/math/blob/main/queueing/README.md#why-waiting-explodes-near-full-load) (why 90% load is too much) · [Many servers and pooling](https://github.com/aman1117/math/blob/main/queueing/README.md#many-servers-and-pooling) (many servers) · [At least one](https://github.com/aman1117/math/blob/main/probability/README.md#at-least-one) (fan-out) · [Percentiles and tail latency](https://github.com/aman1117/math/blob/main/averages_tails/README.md#percentiles-and-tail-latency) (p99) · [Availability and nines](https://github.com/aman1117/math/blob/main/reliability/README.md#availability-and-nines) (nines) · [Durability: failure against repair](https://github.com/aman1117/math/blob/main/reliability/README.md#durability-failure-against-repair) (data loss). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#estimation).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `estimate.hpp` | Units and formatters (`human_bytes`, `human_time`, `human_bits`) with their inverse `parse_quantity`; the classic and 2020s latency tables; `min_rtt_ms` (light in fiber); rules of thumb with their error; `servers_needed` (utilization target, N+2, and two zone-loss policies: survivors stay at the target, or may reach an `emergency_util`); `usl`/`usl_peak` (Amdahl and the Universal Scalability Law); `Calc`, a recorded estimate, and three worked examples (`twitter_like`, `chat_app`, `video_site`). |
| `queue_sim.hpp` | `Dist` (exponential, deterministic, Erlang, hyperexponential, lognormal with a chosen cv); closed forms `mm1`, `erlang_c`, `mmc_wq`, `mg1_wq` (Pollaczek-Khinchine), `kingman_wq` and the inverse `max_load_for_slo`; two simulators: `fcfs_waits` (Lindley's recursion) and `event_sim` (event heap, FIFO/LIFO, integrates n(t) for Little's law). |
| `tail.hpp` | `Leaf` (lognormal body + rare slow mode), `p_any_slow`, `fanout_quantile`, `fanout_sim`, `hedged_sim` (independent copies), `cluster_sim` (20 FCFS servers, hedging with an optional budget, the effective load `rho_eff` and per-slice latency so you can watch a hedge storm's backlog grow), and the naive p99 estimators used as negative controls. |
| `availability.hpp` | The nines (`downtime`), `series`/`parallel`/`k_of_n`, block diagrams evaluated by formula (`availability`) and over all 2^n states (`brute_force`), `steady_state`, durability (`mttdl_exact`, `mttdl_approx`, `simulate_mttdl`) and correlated loss (`p_loss_random` vs `p_loss_copysets`). |
| `estimate.cpp`, `queue_sim.cpp`, `tail.cpp`, `availability.cpp` | The programs: each prints the tables of the header with the same name. |
| `estimation_check.cpp` | 32 checks in under a second: every formula in this README vs simulation or brute force, and three negative controls (p99 from the mean, a shared dependency, unbudgeted hedging). |
| `queue_visual.cpp` | Terminal walkthrough: an M/M/1 queue event by event, a Gantt chart, Little's law checked on that run, the hockey stick, pooling. |
| `make_figures.cpp` → `images/` | Draws the nine figures in this README from the code above (~3 s). |

### Suggested order

1. Read sections 1–3 (why estimate, latency numbers, units). Run `./run estimation/estimate` and
   compare its tables with sections 2–4.
2. Read section 4 (the recipe and three worked examples). Change one assumption in
   `twitter_like()` (e.g. 0.5 → 2 posts per user per day) and rerun: see which rows move.
3. Run `./run estimation/queue_visual` and press Enter through it: one queue, event by event, and
   Little's law on the spot. Then read section 5.
4. Read sections 6–8 and run `./run estimation/queue_sim`; read `queue_sim.hpp`: formulas, then
   `fcfs_waits`, then `event_sim`.
5. Read section 9 and run `./run estimation/tail` (1–2 s): fan-out, hedging, the hedge storm and why
   its p99 depends on how long you run it.
6. Read sections 10–11 and run `./run estimation/availability`.
7. Run `./run estimation/estimation_check`: every claim so far, verified in under a second.
8. Read section 12 (capacity planning), then the case studies and the principal-level lens
   (sections 13–14).
9. Answer the interview questions (section 16) out loud, then do the exercises (section 17).

To redraw the pictures: `./run estimation/make_figures`. Run everything from the repo root; `./run`
builds a program first if it needs to. On Windows, type `.\run.ps1` instead of `./run`.

**Symbols, for looking back.** Each one is explained where it first appears.

| Symbol | Meaning |
|---|---|
| $\lambda$ (lambda) | arrivals per second; in section 11, failures per hour of one disk |
| $\mu$ (mu) | requests per second that one busy server finishes, so $1/\mu$ is the mean service time; in section 11, repairs per hour |
| $c$ | number of servers |
| $a = \lambda/\mu$ | offered load: how many servers are busy on average |
| $\rho = a/c$ (rho) | utilization: the share of time that a server is busy |
| $L$ and $W$ | mean number of requests in the system, and mean time that each one spends there |
| $L_q$ and $W_q$ | the same for the queue alone: waiting, without the service itself |
| $E[S]$ | the average ("expected") service time $S$ |
| $\sigma$ (sigma) | standard deviation, the typical distance from the mean; but contention in section 12 |
| $c_a$ and $c_s$ | standard deviation divided by mean, for the gaps between arrivals and for the service times |
| p50, p99 | the latency that 50% or 99% of the requests stay below |
| $\ln x$ | natural logarithm: the power that turns $e \approx 2.718$ into $x$. For example $\ln 100 \approx 4.6$, because $e^{4.6} \approx 100$ |

---

## 1. Why estimate: numbers decide architectures

An interviewer who asks "how many servers?" doesn't care whether the answer is 140 or 160. They
care whether you know it's ~150 and not ~15 or ~15,000, because each of those is a different
system:

| Your estimate says | The design that follows |
|---|---|
| 50 writes/s, 20 GB total | One relational database with a replica. Done. Sharding would be over-engineering. |
| 50,000 writes/s, 50 TB/year | Partitioning is unavoidable ([`../partitioning/`](../partitioning/)); pick the key now. |
| 1 Tb/s of egress | Bandwidth, not compute, is the bill; you need a CDN ([`../networking/`](../networking/)). |
| A 2 GB working set | It fits in RAM on one box; a cache is cheap ([`../caching/`](../caching/)). |
| 10 ms of budget, 3 cross-region hops | Physically impossible (section 2); change the requirement or the topology. |

An estimate is a chain of multiplications with a unit on every factor. It is worth exactly as
much as its weakest assumption, so the craft is: (1) write each assumption down, (2) round
aggressively so the arithmetic stays in your head, (3) sanity-check the result against something
you know, and (4) say which assumption the design is most sensitive to.

The module covers rates and sizes (sections 3–4), latency under load (5–9: where most candidates
stay vague, and where a server at 90% utilization is not "10% from full" but 5× slower than at 50%)
and reliability (10–12).

**When not to estimate:** when you can measure. A one-hour load test beats a day of queueing
theory. Estimation is for decisions *before* the system exists (interviews, design reviews,
build-vs-buy) and for sanity-checking measurements after.

## 2. Latency numbers every engineer should know

**The problem:** you can't design a 100 ms page if you don't know that a disk seek is 10 ms and a
cross-continent round trip is 150 ms. `estimate.cpp` prints the classic table (circulated by Jeff
Dean and Peter Norvig around 2010) with a "human scale" column in which an L1 hit takes one second:
then a main-memory reference takes 3.3 minutes, an SSD random read 3.5 days, a datacenter round trip
11.6 days, a disk seek 231 days and a California-Netherlands round trip 9.5 years. That is how you
should *feel* these numbers.

![Latency numbers, classic and modern](images/latency_numbers.svg)

**What to look at:** nine orders of magnitude (nine factors of 10) on one axis: left the classic
table, right `LATENCY_MODERN`, rough 2020s values for commodity cloud hardware. The axis is
*logarithmic*: equal distances mean equal ratios, and each vertical line is 1,000 times the one
before it. Three things changed and three didn't. *Changed:* NVMe flash improved random-read
*latency* only modestly (tens to ~100 µs for a 4 KB read; we use 80 µs) but throughput enormously
(hundreds of thousands of IOPS, several GB/s sequential) through parallelism; 100 Gb/s NICs cut the
serialization time of 1 KB from 10 µs to ~80 ns, so in-datacenter round trips are now dominated by
software (kernel, TLS, RPC framework, queueing), typically 100–500 µs within an availability zone
and ~1 ms across zones; memory bandwidth grew, so reading 1 MB from RAM is tens of µs. *Didn't
change:* a DRAM reference is still ~100 ns, a hard-disk seek is still milliseconds, and the speed of
light hasn't moved.

**The speed-of-light floor.** Light in fiber covers about 200 km per millisecond (two thirds of
*c*), so `min_rtt_ms(distance)` = 2 × distance / 200. New York ↔ London is ~5,570 km: at least
**56 ms** round trip in an ideal straight fiber; real paths add detours and routers, and
measured RTTs are typically 70–80 ms. A 4,000 km US coast-to-coast path has a 40 ms floor
(~60–70 ms measured). No protocol or code change beats this: if your design needs synchronous
cross-region writes, every write pays it (the cost of consensus across regions in
[`../consensus/`](../consensus/)).

**How to use the table** (ratios matter more than absolutes):

- A hit in process memory (~100 ns) vs a network cache (~200 µs round trip) is a factor of
  2,000: that is why hot keys get a local cache ([`../caching/`](../caching/)).
- Sequential beats random by orders of magnitude on every medium. 1 MB sequential from an HDD
  (~5 ms at 200 MB/s) costs no more than *one* seek (5–10 ms). That single fact gives you log-structured
  storage engines ([`../storage_engines/`](../storage_engines/)) and Kafka's append-only log
  ([`../messaging/`](../messaging/)).

**Jeff Dean's worked example** (from his 2009 LADIS keynote; see case study 13.3): render a page
of 30 image thumbnails of 256 KB each from disk. Design A reads them one after another:
30 seeks × 10 ms + 30 × 256 KB / 30 MB/s ≈ 300 + 256 ms ≈ **560 ms**. Design B issues all 30
reads in parallel to different disks: one seek + one transfer ≈ 10 + 8.5 ms ≈ **18 ms**. Thirty
seconds of arithmetic, a 30× difference, no code. (Design C caches thumbnails in memory and does
even better; sizing that cache from the working set and a hit-ratio curve is done in
[`../caching/`](../caching/), in its sizing section on working sets and Mattson's curves.)

**When not to trust the table:** when you can benchmark. These are planning numbers; a loaded
NVMe device, a noisy neighbour or a GC pause can be 10× off. Measure, then use the table to
tell whether the measurement makes sense.

## 3. Powers of two, units and rules of thumb

**The problem:** half of all estimation errors are unit errors: bits vs bytes, GB vs GiB, per day vs
per second, peak vs average. `estimate.hpp` makes units explicit and its check proves the formatters
and parser round-trip (`parse_quantity(human_bytes(x)) == x` within 0.48% for 9,000 random values
from 1 ns to 10^21 bytes: three significant digits).

| Power | Approx | Name | Typical thing of that size |
|---|---|---|---|
| 2^10 | 10^3 | KiB (≈ KB) | a short JSON document |
| 2^20 | 10^6 | MiB (≈ MB) | a photo |
| 2^30 | 10^9 | GiB (≈ GB) | an hour of HD video |
| 2^40 | 10^12 | TiB (≈ TB) | one large HDD |
| 2^50 | 10^15 | PiB (≈ PB) | a large data warehouse |
| 2^60 | 10^18 | EiB (≈ EB) | a hyperscale object store |

**Sizes worth memorising:** an int64 or timestamp 8 B; a UUID 16 B (36 chars as text); IPv4 4 B,
IPv6 16 B; a short post with metadata a few hundred bytes; a photo 100 KB–few MB; an hour of
video at 5 Mb/s 2.25 GB.

**Rules of thumb and their actual error**, as printed by `estimate.cpp`. The error is (rule − exact)
/ exact; for one day, (100,000 − 86,400) / 86,400 = +15.7%. Plus means that the rule is too big.

| Rule | Exact value | Error of the rule |
|---|---|---|
| 1 day ≈ 10^5 s | 86,400 s | **+15.7%** |
| 1 year ≈ 3 × 10^7 s | 31,536,000 s | −4.9% |
| 2^10 ≈ 10^3 | 1,024 | −2.3% |
| 2^30 ≈ 10^9 (GiB vs GB) | 1,073,741,824 | −6.9% |
| 2^40 ≈ 10^12 (TiB vs TB) | 1,099,511,627,776 | −9.1% |
| 1 M requests/day ≈ 12 QPS | 11.57 QPS | +3.7% |

"1 day ≈ 10^5 s" is 16% off: fine (other assumptions are worse) but worth saying. The GiB/GB gap
grows with each power: 7% at giga, 9% at tera, 13% at exa. The reason: 2^10 is 1.024 × 10^3, and
every further step multiplies by 1.024 again. A TiB is 2^40 = (2^10)^4 bytes, which is 1.024^4 =
1.0995 TB, so a TB is 1 − 1/1.0995 = 9% smaller.

**Percent or percentage points?** Going from 80% to 85% busy adds 5 percentage *points*. In percent
it is 85/80 − 1 = 6.25% more load. This README says "points" when it means points.

**Bits vs bytes.** Network bandwidth is quoted in bits per second (Gb/s), storage in bytes.
Multiply by 8. A "10 Gb NIC" moves at most 1.25 GB/s; 1 PB/day of egress is 1e15 × 8 / 86,400 ≈
**93 Gb/s** average. `human_bits()` takes bytes/s and prints bits/s so you can't forget.

**Requests per day to QPS:** divide by 86,400 (or 10^5 in your head): 1 M/day ≈ 12 QPS,
100 M/day ≈ 1,160 QPS, 1 B/day ≈ 11,600 QPS, 10 B/day ≈ 116,000 QPS.

**Peak vs average.** Human traffic is diurnal: the busiest hour is typically 2–3× the daily
average for a single-region product, less for a global one whose time zones overlap. Event
traffic is spikier: case study 13.4 shows a 25× tweet-rate spike over the average. Always size
for peak (and say which peak), but compute storage from the average.

**When not to round:** in long chains (fan-out × replicas × retention × growth) errors compound;
keep two significant digits and round only the answer.

## 4. The estimation recipe, with three worked examples

**The problem:** a blank whiteboard and "estimate the scale". Without a recipe you forget a
dimension (usually bandwidth or replication) or mix per-day and per-second numbers. The recipe:

```mermaid
flowchart LR
    A["Users<br/>DAU, actions/user/day"] --> B["Requests/day<br/>reads and writes separately"]
    B --> C["Average QPS<br/>divide by 86,400"]
    C --> D["Peak QPS<br/>times 2-3, or more for events"]
    B --> E["Storage/day<br/>writes x bytes"]
    E --> F["Storage/year<br/>x 365 x replicas x years"]
    D --> G["Bandwidth<br/>QPS x bytes, x8 for bits"]
    D --> H["Machines<br/>peak / per-machine QPS / util<br/>+ zone loss + N+2"]
    E --> I["Cache<br/>hot fraction of working set"]
```

Then **sanity-check**: compare with something you know (one server does ~10^3–10^5 simple
requests/s; one SSD stores a few TB; one NIC moves ~10–100 Gb/s), and **name the dominant
cost** (storage, egress, or compute): that's where design effort should go.

`estimate.hpp` encodes the recipe as a `Calc` whose rows keep their arithmetic (the right-hand
column below), and the capacity step is a function, not a guess. Its idea in one example: the peak
needs 58 servers and there are 3 zones. One zone may fail, so any 2 zones together must hold those
58: 29 servers per zone, 87 in total, plus 2 spares = 89.

```cpp
// estimate.hpp (policy A by default; section 12 explains policy B)
inline i64 servers_needed(double peak, double per_server, double target_util = 0.7, int zones = 1, int spares = 2,
                          std::optional<double> emergency_util = std::nullopt) {
    const auto round_up = [](double x) { return static_cast<i64>(std::ceil(x)); };
    const i64 base = round_up(peak / (per_server * target_util));
    if (zones <= 1) return base + spares;                                         // N+2
    if (!emergency_util) return zones * round_up(base / (zones - 1.0)) + spares;  // A: survivors stay at the target
    return zones * std::max(round_up((base + spares) / (1.0 * zones)),            // B: survivors may run hotter
                            round_up(peak / ((zones - 1) * per_server * *emergency_util)));
}
```

The check compares both policies with a brute-force search over 500 random cases each
(smallest fleet, a multiple of `zones` for policy B, that still carries peak after losing a
zone).

### 4.1 Example 1: a Twitter-like timeline service

Output of `./run estimation/estimate` (assumptions are in the right column; change them and rerun):

```
Example 1: a Twitter-like timeline service
  DAU                               200 M   assumption
  posts/day                         100 M   0.5 posts per user per day
  timeline loads/day               2.00 B   10 timeline loads per user per day
  avg write QPS                  1.16 k/s   posts/day / 86,400
  avg read QPS                   23.1 k/s   loads/day / 86,400
  peak write QPS                 3.47 k/s   x3 daily peak (events: x10-30)
  peak read QPS                  69.4 k/s   x3 daily peak
  fan-out inserts/s               231 k/s   avg write QPS x 200 followers (push model)
  text bytes/day                  30.0 GB   300 B per post incl. metadata
  media bytes/day                 20.0 TB   20% of posts carry 1 MB
  storage/year (x3 replicas)      21.9 PB   (text + media) x 365 x 3
  API egress                    1.11 Gb/s   avg read QPS x 20 posts x 300 B
  media egress (CDN)             370 Gb/s   avg read QPS x 10 images x 200 KB
  timeline cache                  1.28 TB   DAU x 800 post ids x 8 B
  read servers                         89   peak / (2k QPS x 0.6), 3 zones, N+2
```

What the numbers tell you:

- **Reads outnumber writes 20:1**, so the read path gets the engineering: precomputed timelines
  in a cache, the classic news-feed design ([`../interviews/05-news-feed.md`](../interviews/05-news-feed.md)).
- **Fan-out on write turns 1.16k posts/s into 231k timeline inserts/s.** That forces the
  push/pull hybrid: a 50 M-follower account would cost 50 M inserts per post, so celebrities
  are pulled at read time.
- **Media is 99.85% of the bytes** (20 TB/day vs 30 GB of text): text goes to a sharded
  database, media to object storage behind a CDN ([`../blob_storage/`](../blob_storage/)), and
  erasure coding instead of 3× replication would cut 21.9 PB/year to ~10 PB (section 11).
- **Egress is CDN-sized (370 Gb/s) while the API is 1.11 Gb/s**, and the timeline cache (ids
  only, 1.28 TB) is a few dozen nodes ([`../caching/`](../caching/)).

### 4.2 Example 2: a chat app

```
Example 2: a chat app
  DAU                               500 M   assumption
  messages/day                     20.0 B   40 messages sent per user per day
  avg message QPS                 231 k/s   messages/day / 86,400
  peak message QPS                463 k/s   x2 evening peak
  deliveries/s at peak            694 k/s   x1.5 recipients on average (groups)
  message bytes/day               4.00 TB   200 B (100 B text + metadata)
  storage/year (x3 replicas)      4.38 PB   x 365 x 3
  concurrent connections            150 M   30% of DAU online at peak
  connection memory               9.60 TB   64 KB per connection (buffers, TLS)
  connection servers                  752   500k conns/server x 0.6, 3 zones, N+2
  bandwidth in at peak           741 Mb/s   peak QPS x 200 B (+ TLS/framing)
  message servers                     149   (1 write + 1.5 deliveries) x peak / (20k ops x 0.6), 3 zones, N+2
```

The dominant resource is **concurrent connections**, not QPS or bytes: 150 M sockets at 64 KB
is 9.6 TB of memory over ~750 servers, while message bandwidth is under 1 Gb/s. The design work
is in the stateful connection tier ([`../interviews/06-chat-system.md`](../interviews/06-chat-system.md),
[`../networking/`](../networking/)), and the most sensitive assumption is connections per
server: WhatsApp engineers publicly reported over 2 million on one tuned server in 2012, which
would shrink the tier 4×. Saying that out loud shows you know which knob matters.

### 4.3 Example 3: a video-sharing site

```
Example 3: a video-sharing site
  hours uploaded/day                       720 k   500 hours per minute
  bytes per uploaded hour                6.48 GB   ladder 5+2.5+1+0.6+0.3 Mb/s x 3,600 s + 2.25 GB original
  new storage/day                        4.67 PB   hours/day x bytes/hour
  storage/year (x1.4 erasure coded)      2.38 EB   x 365 x 1.4 (RS-style overhead)
  hours watched/day                       1.00 B   assumption: ~1 billion hours/day
  avg concurrent streams                  41.7 M   watch-seconds/day / 86,400 (Little's law)
  avg egress                            104 Tb/s   streams x 2.5 Mb/s
  peak egress                           208 Tb/s   x2 evening peak
  edge servers (100 Gb/s each)            2.98 k   peak / (100 Gb/s x 0.7), before zone redundancy
  transcode CPU-hours/day                 14.4 M   5 renditions x 4 CPU-hours per video hour
```

Both headline assumptions are public orders of magnitude: YouTube has said that more than 500
hours of video are uploaded every minute and that people watch over a billion hours a day.
Video is an infrastructure problem: **2.4 EB/year** of new storage even with erasure coding
(cold renditions move to cheaper tiers) and **~200 Tb/s** of peak egress, which must come from
thousands of edge caches inside ISPs ([`../interviews/10-video-streaming.md`](../interviews/10-video-streaming.md)).
"Concurrent streams = watch-seconds per day / 86,400" is Little's law (next section) in disguise.
Popularity is skewed, so most egress comes from a small hot set that fits in edge caches.

## 5. Little's law: the one formula you can't get wrong

**The problem:** how many requests are in flight? How big should the connection pool be? How
many threads? How long is the queue? All the same question, and it has an exact answer:

```math
L = \lambda \cdot W
```

The average number of items in a system ($L$) equals the arrival rate ($\lambda$) times the
average time each item spends inside ($W$). It holds for any arrival process, any service-time
distribution, any number of servers and any queue discipline, as long as the system is stable
(items don't accumulate forever).

**Three customers first.** Here `##` is one customer for one unit of time:

```
customer 3        ########       stays 4
customer 2      ####             stays 2
customer 1    ########           stays 4
time          0 1 2 3 4 5 6
inside n(t)    1 2 3 2 1 1       1 + 2 + 3 + 2 + 1 + 1 = 10 = 4 + 2 + 4
```

Count the picture column by column (how many are inside) or row by row (how long each one stays):
the total is 10 both ways. Now divide by the 6 units of time. On average $L = 10/6 = 1.67$ customers
are inside. Customers arrive at a rate of $\lambda = 3/6 = 0.5$ and stay $W = 10/3 = 3.33$ on
average, and $0.5 \cdot 3.33 = 1.67$ again.

**Proof sketch (the area argument).** The same for any number of customers. Draw $n(t)$, the number
of items in the system, over a long window $[0, T]$. Each of the $N$ items contributes a horizontal
strip of height 1 and length equal to its time in system $W_i$, so the area under $n(t)$ is the sum
of all times in system. The sign $\int_0^T$ below means exactly this area, between time 0 and time
$T$:

```math
\int_0^T n(t)\,dt = \sum_{i=1}^{N} W_i
\quad\Longrightarrow\quad
\underbrace{\frac{1}{T}\int_0^T n(t)\,dt}_{L}
= \underbrace{\frac{N}{T}}_{\lambda} \cdot \underbrace{\frac{1}{N}\sum_{i=1}^{N} W_i}_{W}
```

That is the whole proof if the system is empty at time 0 and at time $T$. If it isn't, the strips of
a few customers are cut off at the edges. In a stable system that missing piece stays small while
$T$ grows, so it stops mattering (Little's 1961 paper makes this rigorous). `queue_visual.cpp` shows
the proof on 12 customers of an M/M/1 queue. Each line is one event, and the last column is the
running area under $n(t)$:

```
   step   time   event            in service   waiting            n(t)   area under n(t)
      1    0.34   #1 arrives       #1           -                  #          0.00
      2    0.47   #2 arrives       #1           #2                 ##         0.14
      3    1.10   #3 arrives       #1           #2 #3              ###        1.40
      ...
     24   13.57   #12 departs      (idle)       -                  -         54.11

3. Little's law, checked on this run
   area under n(t) from 0 to 13.57           = 54.1139
   sum of every customer's time in system      = 54.1139   (same thing, counted per customer)
   L = area / T = 3.988;  lambda = n / T = 0.884;  W = 4.509;  lambda * W = 3.988
```

`event_sim()` adds up this area in its event loop (`run.area_L += in_system * since_last`),
independently of the per-customer times, and the check confirms $L = \lambda W$ and
$L_q = \lambda W_q$ to within 1e-14 in four very different simulations (FIFO and LIFO, 1 to 4
servers, deterministic to hyperexponential distributions). It is an accounting identity, not an
approximation.

**Uses (each is one multiplication):**

| Question | $\lambda$ | $W$ | $L = \lambda W$ |
|---|---|---|---|
| Concurrent requests in a service | 10,000 req/s | 50 ms | **500** in flight |
| Threads needed, thread-per-request server | 10,000 req/s | 200 ms (slow backend) | **2,000** threads (~2 GB of 1 MB stacks: go async) |
| DB connections busy on average | 2,000 queries/s | 5 ms | **10** connections (size the pool with section 7) |
| Concurrent video streams | — | — | 1 B hours watched per day = 41.7 M hours per hour, so **41.7 M** streams (example 3) |
| Messages sitting in a queue | 5,000 msg/s | 2 s end-to-end lag | **10,000** messages in the queue |
| Bytes in flight on a link (bandwidth-delay product) | 10 Gb/s | 80 ms RTT | **100 MB** must be unacknowledged to fill the pipe |

The last row (the bandwidth-delay product) is why TCP windows must be large on long fat links
([`../networking/`](../networking/)). Read the table backwards too: a pool of 10 connections
with 5 ms queries can never exceed 10 / 0.005 = 2,000 queries/s. **Throughput is concurrency
divided by latency**, which is why a latency regression in a dependency caps your throughput
(the pool fills with slow calls) and then cascades.

**When not to use it:** for percentiles (it is about averages) or for a system that is not in
steady state (a queue that grows without bound). It also doesn't tell you $W$; queueing theory
does.

## 6. Queueing I: M/M/1 and the hockey stick

**The problem:** your service takes 1 ms of CPU per request and the server is 80% busy. What is
the latency? Not 1 ms: on average 5 ms, and the p99 is 23 ms. This section derives why.

**Notation (Kendall).** A/S/c = arrivals / service / servers; M = Markovian (Poisson arrivals,
exponential service), D = deterministic, G = general. M/M/1: Poisson arrivals at rate $\lambda$,
exponential service at rate $\mu$, utilization $\rho = \lambda/\mu < 1$.

- **Exponential** times are mostly short and sometimes long: a service takes longer than $t$ with
  probability $e^{-\mu t}$. They have no memory: however long you have waited, the remaining time
  looks the same as at the start.
- **Poisson** arrivals come independently of each other at a steady average rate. The gaps between
  them are exponential.

Without memory, only the *number* of requests in the system matters, not how long each one has been
there. That is what makes the next steps possible.

**Derivation.** Let $P_n$ be the share of the time with exactly $n$ requests in the system. The
number goes up by one at rate $\lambda$ and down by one at rate $\mu$ (a *birth-death chain*). In
the long run it steps up from $n$ to $n+1$ as often as it steps back, so
$\lambda P_n = \mu P_{n+1}$, or $P_{n+1} = \rho P_n$: each share is $\rho$ times the one before. All
shares add up to 1, and $1 + \rho + \rho^2 + \dots = 1/(1-\rho)$ (for $\rho = 0.5$:
$1 + 0.5 + 0.25 + \dots = 2$), so $P_0 = 1-\rho$ and $P_n = (1-\rho)\rho^n$: a geometric
distribution.

The mean number in the system is $L = \sum_n n P_n$. At $\rho = 0.5$ this is
$1 \cdot 0.25 + 2 \cdot 0.125 + 3 \cdot 0.0625 + \dots = 1$. In general, replace $P_n$ by
$\rho P_{n-1}$ to get $L = \rho \sum_n n P_{n-1}$. This is the old sum with every count one larger,
so it equals $L + 1$. Solving $L = \rho (L + 1)$ gives $L = \rho/(1-\rho)$.

For the percentiles you need the whole distribution. An arrival that finds $n$ requests must sit
through $n+1$ exponential services (the one in progress counts as a whole one, because it has no
memory), where $n$ is geometric. Such a random sum is again exponential, with rate $\mu-\lambda$.
The time $t_q$ that a share $q$ of the requests stays below solves $e^{-(\mu-\lambda)t_q} = 1-q$;
take the logarithm of both sides, and put $q = 0.99$ for the p99. All results together:

```math
\begin{aligned}
L &= \sum_n n P_n = \frac{\rho}{1-\rho}
&&\text{(mean number in system)} \\
W &= \frac{L}{\lambda} = \frac{1}{\mu - \lambda} = \frac{1/\mu}{1-\rho}
&&\text{(Little's law: mean time in system)} \\
W_q &= W - \frac{1}{\mu} = \frac{\rho}{\mu - \lambda}
&&\text{(mean wait before service)} \\
P(\text{time in system} > t) &= e^{-(\mu-\lambda)t}
\;\Rightarrow\; t_{q} = \frac{-\ln(1-q)}{\mu - \lambda}
&&\text{(so } p99 = \tfrac{\ln 100}{\mu-\lambda} \approx \tfrac{4.6}{\mu-\lambda}\text{)}
\end{aligned}
```

**The numbers** (service time 1 ms; from `queue_sim.cpp`, 300,000 simulated customers per row):

| $\rho$ | Mean wait, formula | Mean wait, simulated | Time in system | p99, formula | p99, simulated |
|---|---|---|---|---|---|
| 0.50 | 1.00 ms | 1.01 ms | 2 ms | 9.2 ms | 9.1 ms |
| 0.70 | 2.33 ms | 2.36 ms | 3.3 ms | 15.4 ms | 15.4 ms |
| 0.80 | 4.00 ms | 4.08 ms | 5 ms | 23.0 ms | 23.6 ms |
| 0.90 | 9.00 ms | 9.67 ms | 10 ms | 46.1 ms | 53.5 ms |
| 0.95 | 19.0 ms | 21.3 ms | 20 ms | 92.1 ms | 111 ms |

The check verifies mean and p99 within 5% at $\rho$ = 0.5, 0.7, 0.8 (at 0.8: 4.04 vs 4.00 and 23.9
vs 23.0). At 0.9+ the simulation is visibly off, itself a lesson: near saturation the queue needs a
long time to forget its past. This *relaxation time* is $1/(1-\sqrt{\rho})^2$ service times: 12 at
50% load, 380 at 90%, which is 33 times longer. So **a load test at 90% must run far longer than one
at 50% to give a stable p99.**

![The hockey stick](images/hockey_stick.svg)

**What to look at:** latency divided by service time on a log scale, formula lines and simulated
points. From 50% to 80% utilization the mean goes from 2× to 5× the service time; from 80% to 95% it
goes from 5× to 20×. The p99 curve is the mean curve shifted up by a factor of $\ln 100 \approx 4.6$
(exponential tail). In the shaded knee, small steps hurt: at 90% busy, 5 more points of load double
the latency (10× to 20×). This is why capacity plans target 50–70% utilization for latency-sensitive
services and why "the CPU is only at 85%" is not reassuring.

**Why it explodes.** Waiting is caused by *variability*: with arrivals exactly every 1.25 ms and
service exactly 1 ms, nobody would ever wait at 80%. Queues form when requests bunch up or one is
long, and the server needs spare capacity to drain them: 20% at 80% load, 5% at 95%, so bursts take
4× longer to clear and start to overlap. In `queue_visual.cpp`'s Gantt chart, customer #3 takes 4.4
time units and #4, #5, #6 wait 5–6 units each behind it.

**When the model is wrong:** real arrivals are burstier than Poisson and service times
heavier-tailed than exponential (section 8); servers have many cores (section 7); and clients
time out and retry, which can make overload self-sustaining (metastable failure,
[`../reliability/`](../reliability/)).

## 7. Queueing II: M/M/c, Erlang C and why pooling wins

**The problem:** you have 4 servers at 80% each. Should each have its own queue (requests
randomly assigned) or should one queue feed all four (any free server takes the next request)?

**Two servers by hand.** Take $c = 2$ servers and an offered load $a = \lambda/\mu = 1$: on average
one of them is busy, $\rho = a/c = 0.5$. Compare how often each number of requests occurs, as in
section 6. Give "0 requests" the weight 1. Then "1 request" weighs $a = 1$; "2 requests" weighs
$a^2/2 = 0.5$, because two busy servers finish twice as fast; and every further request halves the
weight again. So the states with both servers busy weigh $0.5 + 0.25 + 0.125 + \dots = 1$ together.
A request has to wait only in those states: probability $1/(1 + 1 + 1) = 1/3$.

**Erlang C** is the same calculation for any $c$ servers with offered load $a = \lambda/\mu$ Erlangs
($\rho = a/c$). The top is the weight of "all servers busy", the bottom is the weight of all states,
and $c!$ means $1 \cdot 2 \cdot 3 \cdots c$. The probability that an arriving request has to wait is

```math
C(c, a) = \frac{\dfrac{a^c}{c!}\,\dfrac{c}{c-a}}{\displaystyle\sum_{k=0}^{c-1}\frac{a^k}{k!} + \frac{a^c}{c!}\,\frac{c}{c-a}},
\qquad
W_q = \frac{C(c,a)}{c\mu - \lambda},
\qquad
P(\text{wait} > t) = C(c,a)\,e^{-(c\mu-\lambda)t}
```

$W_q$ is the *mean* wait; the last formula is about the wait of a single request.

`erlang_c()` computes it through the numerically stable Erlang B recursion rather than factorials
($B_k = aB_{k-1}/(k + aB_{k-1})$, then $C = B/(1 - \rho(1-B))$ at the end), so it
works for thousands of servers. The check simulates M/M/4 at $\rho$ = 0.8: mean wait 0.729 vs
formula 0.746, $P(\text{wait})$ 0.596 vs 0.596.

**Pooling at the same 80% utilization** (`pooling_table(0.8)`, mean wait in service times):
$c$ separate M/M/1 queues always wait **4.00**; one shared queue waits

| Servers $c$ | 1 | 2 | 4 | 8 | 16 | 32 |
|---|---|---|---|---|---|---|
| Mean wait, shared M/M/c | 4.000 | 1.778 | 0.746 | 0.286 | 0.095 | 0.025 |
| $P(\text{wait})$ (Erlang C) | 0.800 | 0.711 | 0.596 | 0.458 | 0.305 | 0.161 |

Same hardware, same load: one queue in front of 8 servers waits **14× less** than 8 separate
queues (the check measures 4.11 vs 0.300 in simulation). With separate queues, one server can
have a line while its neighbour idles; with a shared queue that never happens.

![Pooling and how hot you can run](images/pooling.svg)

**What to look at:** left, mean wait vs utilization for one shared queue with 1, 2, 4, 16 and 64
servers (lines: Erlang C; dots: simulated M/M/4). At 80% utilization the 64-server pool barely
queues at all. Right, the inverse question solved by `max_load_for_slo()`: the highest utilization
at which the p99 *queueing delay* stays under 1, 2, 5 or 10 service times. With a 2× SLO, one server
may run at only **6.5%**, 8 servers at **77%**, 32 at **93.6%**, 128 at **98.3%** (the check
simulates the 8-server case at that load and measures p99 wait 2.07 vs the 2.0 target). Big pools
can run hot; small pools can't. The 6.5% looks strange, so check it: one server makes a share $\rho$
of the requests wait, and a wait of more than 2 service times has probability
$\rho e^{-2(1-\rho)} = 0.065 \cdot 0.154 = 0.01$, exactly the 1% that a p99 allows.

**Uses:**

- **Connection-pool sizing.** 2,000 queries/s at 5 ms is $a = 10$ Erlangs. Erlang C gives
  $P(\text{wait})$ = 68% with 11 connections, 10% with 15, 3.1% with 17 and 0.4% with 20. A rule of
  thumb from call centres, *square-root staffing* $c \approx a + \beta\sqrt{a}$ with
  $\beta \approx 1.5$–2, gives 15–17 for $a = 10$. Why the root: the number of busy connections
  varies around its mean $a$ with a standard deviation of about $\sqrt{a}$, and $\beta$ says how
  many standard deviations of margin you buy. Pool size = average concurrency (Little) plus a safety
  margin that grows only with $\sqrt{a}$.
- **Load balancing.** "Join the shortest queue" or least-outstanding-requests balancers
  ([`../networking/`](../networking/)) approximate one shared queue; random or round-robin
  assignment behaves like separate queues.
- **Cores and threads.** A 32-core server with a shared run queue is an M/M/32-like system and
  can run much hotter than 32 independent single-core boxes.

**When not to pool:** when requests are very heterogeneous (a 10 s report query blocks short
queries behind it: give it its own pool, a *bulkhead* in [`../reliability/`](../reliability/)),
when the shared queue becomes a contention point or shared fate, and when isolation is the goal
(tenants, priorities). Pooling optimizes the average; isolation protects the important tail.

## 8. Queueing III: variance matters (Pollaczek-Khinchine and Kingman)

**The problem:** two services both take 1 ms on average and both run at 80%. One has a mean wait
of 2 ms and the other 10 ms. The difference is the *variance* of service time.

**Measuring the spread.** Four requests take 1, 1, 3 and 3 ms. Their mean is $E[S] = 2$ ms. The
*standard deviation* $\sigma_S$ is the typical distance from the mean (square the distances, take
the average, then the root): every request is 1 ms away, so $\sigma_S = 1$ ms. The *coefficient of
variation* compares the two, $c_s = \sigma_S / E[S] = 0.5$. It is 0 if all requests take the same
time and 1 for exponential times.

**Pollaczek-Khinchine (M/G/1, exact).** With Poisson arrivals and any service distribution with mean
$E[S]$ and coefficient of variation $c_s$:

```math
W_q = \frac{\rho}{1-\rho}\cdot\frac{1 + c_s^2}{2}\cdot E[S]
```

Why the square: a request that finds the server busy must wait for the *rest* of the service in
progress. Long services cover more of the time line: a service of length $s$ is hit with a chance
proportional to $s$, and then $s/2$ of it is left on average. So long services count twice, and the
mean rest is $R = \frac{1 + c_s^2}{2} E[S]$: half a service if all are equal, more if they vary. The
server is busy a share $\rho$ of the time, and the $L_q = \lambda W_q$ requests already in line add
$\lambda W_q E[S] = \rho W_q$. So $W_q = \rho R + \rho W_q$, which gives the formula.

Deterministic service ($c_s = 0$) waits exactly **half** as long as exponential ($c_s = 1$); a
service with $c_s = 2$ waits 2.5× as long as exponential. The check measures both: M/D/1 at
$\rho$ = 0.8 waits 1.96 vs M/M/1 4.09 on the same arrival stream (ratio 0.480, formula 0.5), and
hyperexponential service with $c_s = 2$ at $\rho = 0.7$ waits 5.86 vs P-K 5.83.

**Kingman's formula (G/G/1, approximate)** generalizes to non-Poisson arrivals with coefficient
of variation $c_a$:

```math
W_q \approx \underbrace{\frac{\rho}{1-\rho}}_{\text{utilization}} \cdot \underbrace{\frac{c_a^2 + c_s^2}{2}}_{\text{variability}} \cdot \underbrace{E[S]}_{\text{time scale}}
```

It is exact for M/G/1 ($c_a = 1$) and tight in heavy traffic. The check runs two G/G/1 queues at
$\rho = 0.9$: smooth Erlang-4 arrivals with lognormal service ($c_a = c_s = 0.5$) wait 2.08 vs
Kingman 2.25, and bursty hyperexponential arrivals ($c_a = 1.5$) with exponential service
($c_s = 1$) wait 15.0 vs $9 \cdot (1.5^2 + 1^2)/2 = 14.6$. For $c$ servers, the Allen-Cunneen
approximation scales the M/M/c wait by the same variability factor (`allen_cunneen_wq()`).

![Variance matters](images/kingman.svg)

**What to look at:** mean wait vs utilization for service-time cv of 0, 0.5, 1 and 2 (lines:
formula; dots: simulation with 120,000 customers each). The four curves have the same shape (the
$\rho/(1-\rho)$ hockey stick) shifted by a constant factor: at $\rho = 0.8$ the waits are 2.0, 2.5,
4.0 and 10.0 service times. Halving the variability buys as much as a large utilization cut: going
from cv 2 to cv 1 at 80% load (10 → 4 service times) saves as much wait as dropping the load from
80% to about 62% (solve $2.5 \rho/(1-\rho) = 4$: $\rho = 4/6.5 = 0.615$).

**What this means in practice:**

- **Reduce service-time variance.** Split big requests (pagination, chunked uploads), cap work
  per request, move slow operations (reports, exports) to their own queue, avoid GC pauses and
  lock convoys. Every one of these lowers $c_s$.
- **Reduce arrival burstiness.** Jitter on retries and cron jobs ([`../reliability/`](../reliability/)),
  smoothing producers with a queue ([`../messaging/`](../messaging/)), token buckets at the edge.
  Synchronized clients ($c_a \gg 1$) are the classic way a "70% utilized" service falls over.
- **Queue discipline changes the tail, not the mean.** The check runs the same M/M/1 arrivals
  through FIFO and LIFO: mean time in system 5.14 vs 5.22, but p99 **23.8 vs 68.3**. Theory says
  that the means are equal for any order that ignores service times: who is served next does not
  change *how many* are in the system, so by Little's law it does not change the mean time either.
  LIFO looks terrible here, yet it is used deliberately under overload (adaptive LIFO, described in
  Ben Maurer's "Fail at Scale", ACM Queue 2015; see also [`../reliability/`](../reliability/)): when
  requests behind a timeout are already lost, serving the newest first saves the requests that can
  still succeed.

**When not to use these formulas:** for strongly non-stationary traffic (a flash sale is a
transient, not a steady state; simulate it), for systems with feedback (retries, autoscaling),
and for heavy-tailed service times with infinite variance, where the mean wait itself is
unbounded and only percentiles from a simulation or measurement mean anything.

## 9. Tail latency: percentiles, fan-out and "The Tail at Scale"

**The problem:** dashboards say the average is 30 ms and users say the product is slow. Both
are right: averages hide the slow requests, and fan-out systems are made of them.

### 9.1 Why averages lie

Take the leaf model in `tail.hpp`: 98% of calls follow a lognormal body with mean 10 ms; 2% hit a
slow mode with mean 1 s (a GC pause, a compaction, a noisy neighbour, a cold cache). *Lognormal*
means that the logarithm of the latency follows a bell curve: most calls are near the middle, a few
take much longer. Over 100,000 simulated calls:

| Statistic | Value | What it describes |
|---|---|---|
| p50 | ~9 ms | the typical call |
| mean | 0.98 × 10 + 0.02 × 1,000 = 29.8 ms | almost nobody: calls take ~10 ms or ~1 s |
| p99 | **952 ms** | the slow mode |
| "p99 ≈ mean" | 30 ms | 32× too low |
| "p99 ≈ mean + 2.33 σ" (normal approximation) | 368 ms | 2.6× too low |

The last row pretends that latency follows a bell curve. 99% of a bell curve lies below the mean
plus 2.33 standard deviations σ, and σ is 145 ms here.

This is the module's main negative control: from a 20,000-call sample, the empirical percentile
predicts fresh traffic's p99 within ±20% (947 vs 956 ms) while the mean and the normal
approximation fail the same test. Summarize latency with percentiles, and never average
percentiles across servers (mergeable histograms: [`../observability/`](../observability/)).

### 9.2 Fan-out amplification

A search query, a news feed or a microservice page often calls $n$ backends in parallel and waits
for **all** of them. Its latency is the *maximum* of $n$ leaf latencies. If each leaf is slow with
probability $p$, independently, then all $n$ are fast with probability $(1-p)^n$, and

```math
P(\text{request is slow}) = 1 - (1-p)^n \approx 1 - e^{-pn}
```

With $p$ = 1% and $n = 100$: $0.99^{100} = 0.366$, so 63% of the requests are slow. The $e$ comes
from $\ln(1-p) \approx -p$ for small $p$; here $e^{-1} = 0.368$, almost the same.

The request's percentiles follow in the same way. Let $F(x)$ be the share of leaf calls that take at
most $x$. The request takes at most $x$ only if all $n$ leaves do: probability $F(x)^n$. For the
request's p99, set $F(x)^n = 0.99$, so $F(x) = 0.99^{1/n}$ (the $n$-th root), a much higher
percentile of one leaf. Then read the graph of $F$ backwards, which is what $F^{-1}$ means: which
latency has this share of the calls below it?

```math
\text{request } t_q = F^{-1}\!\left(q^{1/n}\right) \qquad\text{e.g. } p99 \text{ of a 100-way fan-out} = F^{-1}(0.99^{1/100}) = \text{leaf } p99.99
```

From `tail.cpp` (leaf slow with p = 1%, 4,000 simulated requests per row):

| Leaves $n$ | $P(\ge 1 \text{ slow})$, formula | simulated | request p50 | request p99 |
|---|---|---|---|---|
| 1 | 1.0% | 1.2% | 9 ms | 722 ms |
| 10 | 9.6% | 9.9% | 19 ms | 1,390 ms |
| 50 | 39.5% | 40.2% | 32 ms | 1,740 ms |
| 100 | 63.4% | 63.9% | **829 ms** | 1,842 ms |
| 500 | 99.3% | 99.4% | 1,309 ms | 2,215 ms |

At 100 leaves the *median* request is slow. Even without a slow mode the tail shifts: for a
pure lognormal leaf (mean 10 ms, cv 0.5) the exact p99 is 26.8 ms for one leaf, 38.5 ms for
10 and 51.8 ms for 100 (the check confirms the quantile-of-max formula by simulation: 39.8 vs
38.5 ms at n = 10, 48.9 vs 47.6 ms at n = 50).

![Fan-out amplification](images/fanout.svg)

**What to look at:** left, $1-(1-p)^n$ for leaf slow-probabilities of 0.1%, 1% and 5%, with
simulated points for 1%. A 1-in-100 event at the leaf becomes a 63% event at 100 leaves, and a
1-in-1,000 event becomes 63% at 1,000 leaves. Right, the request's p50 and p99 vs fan-out: the p50
jumps from 32 ms to 829 ms between 50 and 100 leaves, exactly where $(1-p)^n$ crosses 50%:
$0.99^n = 0.5$ gives $n = \ln 0.5 / \ln 0.99 = 69$. The leaf *mean* (dashed, 20 ms) tells you none
of this.

### 9.3 Fighting the tail: hedged and tied requests

You cannot make every leaf fast, but you can make the request tolerant of slow leaves. The main
techniques from "The Tail at Scale":

| Technique | How it works | Cost / use when |
|---|---|---|
| **Hedged request** | If no answer after delay $d$ (e.g. the p95), send a second copy; use the first answer | about $P(\text{latency} > d)$ extra requests; idempotent reads |
| **Tied request** | Enqueue on two replicas, each told about the other; the first to *start* cancels the other | Little extra work; when queueing dominates |
| **Micro-partitions** | ~10–100 partitions per machine so load moves in small pieces | Routing state ([`../partitioning/`](../partitioning/)) |
| **Selective replication** | Extra replicas for hot items only | Memory; skewed popularity ([`../caching/`](../caching/)) |
| **Latency-induced probation** | Stop sending to a slow server, keep probing it | Lost capacity (outlier ejection, [`../networking/`](../networking/)) |
| **Good-enough results** | Answer when 95–99% of leaves replied | Slightly worse results; search, feeds |
| **Canary requests** | Send to 1–2 leaves first, then fan out | One extra RTT; query-of-death protection |

```mermaid
sequenceDiagram
    participant C as Client
    participant A as Replica A
    participant B as Replica B
    C->>A: GET key
    Note over C: wait d = p95 of normal latency, about 22 ms
    C->>B: GET key, hedge
    B-->>C: value after 9 ms
    Note over C: use the first answer
    C->>A: cancel, best effort
    A-->>C: late value, ignored
```

From `tail.cpp`, independent replicas, leaf with a 2% slow mode:

| Policy | p99 | p99.9 | Extra requests |
|---|---|---|---|
| No hedging | 951.5 ms | 1,531.7 ms | 0% |
| Hedge at p90 (17.3 ms) | 27.9 ms | 39.9 ms | 10.0% |
| Hedge at p95 (21.7 ms) | **31.6 ms** | 44.1 ms | **5.0%** |
| Hedge at p99 (951.5 ms) | 950.0 ms | 968.2 ms | 1.0% |

Hedging at the p95 cuts the p99 by 30× for 5% more requests. It works so well because the request is
slow only if *both* copies are: 0.02 × 0.02 = 0.04%, far below the 1% that defines the p99. Hedging
at the p99 is useless here: the delay is already inside the slow mode. The rule: **hedge at a delay
just above the fast mode**, and the extra load equals the fraction of requests slower than the
delay.

### 9.4 Hedges are load too: the hedge storm

The independent-copies model ignores that a hedge consumes a server. `cluster_sim()` puts 20
FCFS servers with lognormal service times (mean 1 ms, cv 2) behind random dispatch, and hedges
after the no-hedge p95 at each load, with copies never cancelled. Every hedge is a full extra
request, so the load the servers really carry is

```math
\rho_{\text{eff}} = \rho \cdot (1 + h), \qquad h = \text{hedges per request}
```

and as soon as $\rho_{\text{eff}} > 1$ there is no steady state (section 6): the backlog grows for
as long as the overload lasts and *any* percentile you measure depends on how long you measured.
From `./run estimation/tail` (60,000 requests per run; the extra load is hedges per request over the
whole run, $\rho_{\text{eff}}$ is measured on the last tenth of the run, where a storm has fully set
in):

| Utilization | p99, no hedging | p99, hedged (no budget) | extra load (whole run) | $\rho_{\text{eff}}$ (last tenth) | p99, hedged + 5% budget |
|---|---|---|---|---|---|
| 30% | 19.2 ms | **9.8 ms** | +5% | 0.32 | 9.9 ms (+5%) |
| 50% | 28.8 ms | 17.4 ms | +6% | 0.54 | 18.4 ms (+5%) |
| 70% | 46.2 ms | 34.0 ms (this seed; see below) | +7% | 0.78 | 39.1 ms (+5%) |
| 75% | 53.2 ms | **unbounded** ($\rho_{\text{eff}} > 1$) | +27% | 1.50 | 48.5 ms (+5%) |
| 85% | 72.4 ms | **unbounded** ($\rho_{\text{eff}} \approx 0.85 \times 2.0 = 1.70$) | +69% | 1.70 | 85.0 ms (+5%) |

The two load columns differ because a storm starts partway through a run: at 75% the whole run
averages +27% extra requests, but by the last tenth nearly every request is hedged
($0.75 \times 2 = 1.50$). The same section of `tail.cpp` scans 5 seeds × 100,000 requests per load:
**0 of 5 seeds tip at 65%, 4 of 5 at 70%, 5 of 5 at 75%** (last-tenth $\rho_{\text{eff}}$ 1.40 for
each tipped run at 70%, 0.88 for the one that held). The table's single 70% run held; most
100,000-request runs at that load do not.

"Unbounded" is literal. At 85% with a fixed 43.6 ms hedge delay, the unbudgeted p99 is 70 ms
after 20,000 requests (the storm has not started yet), **1,667 ms** after 60,000, **3,774 ms**
after 120,000 and **9,120 ms** after 240,000 (14 s of simulated traffic); the budgeted run stays
at 80–118 ms with a run-average $\rho_{\text{eff}} = 0.89$ at every length. Once the storm runs
($\rho_{\text{eff}} \approx 1.7$), each server receives ~1.7 s of work per second of time, so the
wait climbs by ~0.7 s for every simulated second. Any single p99 number for an unstable
configuration is an artifact of the run length, which is why the table refuses to print one.

![Hedged requests](images/hedging.svg)

**What to look at:** left, the independent-replica model: p99 and p99.9 stay around 20–50 ms for any
hedge delay up to the p97 and jump back to ~1 s once the delay enters the slow mode, while the
extra-request line falls from 50% (hedging at the median) to 1%. Right, the cluster with real
queues: hedging cuts the p99 by about 40–45% at 20–40% load and by almost 30% at 60–70%. From 75%
the plotted 40,000-request unbudgeted runs (red ×) are unstable; at 70% this seed held, but 4 of 5
longer runs tip (5-seed scan above), so the threshold is ~70%. The unstable points are wherever the
40,000-request run happened to stop, not steady-state values. The green line (a **hedge budget**
capping hedges at 5% of requests, the same idea as a retry budget in
[`../reliability/`](../reliability/)) stays finite at every load; near saturation even budgeted
hedging is worse than none (its p99 is about 40% higher at 85–90% load), because there is no spare
capacity to spend.

![The hedge storm](images/hedge_storm.svg)

**What to look at:** left, one 120,000-request run at 85%: the mean latency of each slice of
arrivals. Without hedging (grey) and with a budget (green) it wanders between 8 and 33 ms for the
whole run; without a budget (red) it tracks the others for ~1.5 s, then a burst pushes enough
requests past the hedge delay that the hedges themselves create the next burst, and the backlog
grows without stopping (3.7 s of mean latency by the end of the run). Right, $\rho_{\text{eff}}$ at
the end of 100,000-request runs, 5 seeds per load: up to 65% every unbudgeted run stays stable; at
70%, 4 of 5 runs tip over; from 75% every run does, and once tipped nearly every request is hedged,
so $\rho_{\text{eff}}$ sits on the $2\rho$ line. With a 5% budget $\rho_{\text{eff}} \le 1.05\rho$
by construction and every run stays below 1. So: **unbudgeted hedging is unstable above about 70%
load here** (the threshold moves with the service-time variance and the hedge delay), and it is
*metastable* near the threshold: a run can look healthy for seconds and then tip.
`estimation_check.cpp` uses this as a negative control (at 85%: $\rho_{\text{eff}}$ = 1.70 and the
mean latency grows 73× from the 2nd to the 10th tenth of the run, while the budgeted run has a
run-average $\rho_{\text{eff}}$ = 0.89 and a p99 of 86 ms vs 74 ms without hedging).

**When not to hedge:** non-idempotent writes (a double charge unless the API is idempotent,
[`../api_design/`](../api_design/)), saturated servers, slowness correlated across replicas,
and without a budget.

## 10. Availability math: nines, composition and the independence trap

**The problem:** "four nines" is a promise about minutes. You need to know how many minutes,
how the nines of your dependencies combine, and when the combination formula lies.

### 10.1 The nines

From `availability.cpp`, with a 30-day month. Each entry is (1 − availability) × period: for 99.9%
and a month of 43,200 minutes, 0.001 × 43,200 = 43.2 min.

| Availability | Downtime / year | / month | / week | / day |
|---|---|---|---|---|
| 99% ("two nines") | 3.65 days | 7.2 h | 1.68 h | 14.4 min |
| 99.5% | 1.83 days | 3.6 h | 50.4 min | 7.2 min |
| 99.9% | 8.76 h | **43.2 min** | 10.1 min | 1.44 min |
| 99.95% | 4.38 h | 21.6 min | 5.04 min | 43.2 s |
| 99.99% | 52.6 min | **4.32 min** | 1.01 min | 8.6 s |
| 99.999% | 5.26 min | 25.9 s | 6.0 s | 0.86 s |

Each nine is 10× less downtime and usually much more than 10× the engineering. Four nines is
4.3 minutes a month, less than it takes a human to be paged and log in, so every failure must be
handled automatically. The downtime budget is the **error budget** that SLO alerting spends
([`../observability/`](../observability/)).

![Availability: dependencies multiply, and the nines](images/availability.svg)

**What to look at:** left, expected yearly downtime of a service that needs *all* of $n$
dependencies, on a log scale, with the 99.9% and 99.99% targets as dotted lines. With 99.99%
dependencies, 10 of them already use the whole 99.9% budget and 30 cost 26 hours a year (the whole
is 99.70%); with 99.9% dependencies, a single one uses up the whole 99.9% budget. Right, the
downtime budget of each level, per year and per 30-day month.

### 10.2 Composition

**A quorum by hand.** Three nodes, each up 99% of the time; the service needs any 2 of them. It
works if all three are up, $0.99^3$ = 97.03%, or if exactly one is down. There are 3 choices of
which one: $3 \cdot 0.99^2 \cdot 0.01$ = 2.94%. Together that is 99.97%. In general, where $\prod$
means "multiply them all" as $\sum$ means "add them all":

```math
A_{\text{series}} = \prod_i A_i
\qquad
A_{\text{parallel}} = 1 - \prod_i (1 - A_i)
\qquad
A_{k\text{-of-}n} = \sum_{j=k}^{n} \binom{n}{j} A^j (1-A)^{n-j}
```

The last sum adds the cases with exactly $j = k, k+1, \dots, n$ nodes up, and $\binom{n}{j}$ ("n
choose j") counts which $j$ nodes those can be.

- **Series (hard dependencies):** availabilities multiply, so the whole is worse than its worst
  part. 99.99% × 99.99% × 99.9% = 99.88%.
- **Parallel (redundancy):** unavailabilities multiply. Two independent 99% replicas give
  1 − 0.01² = **99.99%**; two 99.9% replicas give 99.9999%.
- **Quorum (k-of-n):** a 2-of-3 quorum of 99% nodes is up **99.97%** of the time; of 99.9% nodes,
  99.9997% ([`../consensus/`](../consensus/)).

`availability.hpp` evaluates a block diagram such as
`in_parallel({in_series({"app1", "db"}), in_series({"app2", "db"})})` two ways: `availability()`
applies the formulas recursively, `brute_force()` sums the probability of every up/down state of the
distinct components in which the system works. On 200 random diagrams they agree to within 1e-15.

### 10.3 The independence trap (negative control)

The formulas assume every block fails independently. Now give both "redundant" app servers the
same database:

```mermaid
flowchart LR
    U["Users"] --> LB["Load balancer"]
    LB --> A1["App 1<br/>99%"]
    LB --> A2["App 2<br/>99%"]
    A1 --> DB["One database<br/>99.9%"]
    A2 --> DB
```

| Method | Availability | Unavailability |
|---|---|---|
| Formula on the diagram (treats the two DB boxes as independent) | 99.9879% | 1.2e-4 |
| Brute force (one real DB) | **99.8900%** | 1.1e-3 |

The formula claims **9× less downtime** than reality (the check's availability negative
control); the truth is $A_{DB} \times (1 - 0.01^2)$, a single point of failure in series with
everything. Real systems hide many shared components: DNS, config, the deploy pipeline, the
region, the same bad input (a query of death). **Redundancy only multiplies unavailabilities
when failures are independent**, and much of reliability engineering (cells, shuffle sharding,
staggered deploys, [`../reliability/`](../reliability/)) is about making that true.

### 10.4 MTTF, MTTR and retries

A component that runs MTTF hours on average before it fails, and then takes MTTR hours to repair,
repeats a cycle of MTTF + MTTR hours. It is up for the first part of each cycle, so its availability
is

```math
A = \frac{\text{MTTF}}{\text{MTTF} + \text{MTTR}}
```

The check simulates such cycles: 99.0151% vs 99.0099% for MTTF 100 h, MTTR 1 h. Recovering faster is
usually cheaper than failing less: a 1-minute automatic failover instead of a 1-hour manual one is
60× less downtime for the same failure rate.

**Retries** turn a 99% call into $1 - 0.01^k$ *only if* attempts fail independently (a
transient drop, not an overloaded server, where retries add load,
[`../reliability/`](../reliability/)).

**When not to trust nines:** a fleet-wide time average hides who was affected; a 99.99% fleet
can contain a customer who was down for an hour. Measure per request and per customer.

## 11. Durability math: how likely is data loss?

**The problem:** "we keep 3 replicas" sounds safe. How safe? And why do real systems still lose
data?

**The model.** A replica group of $r$ copies, each disk failing independently at rate
$\lambda = 1/\text{MTTF}$, each lost copy re-replicated in MTTR on average (rate
$\mu = 1/\text{MTTR}$). Data is lost when all $r$ copies are gone before repair. That is a
birth-death chain on "copies lost" ($k = 0 \dots r$) with failure rate $(r-k)\lambda$ and repair
rate $k\mu$, absorbed at $k = r$. Let $\tau_k$ be the expected time to go from $k$ to $k+1$ lost
copies. With $k$ copies lost, either the next copy fails, or a repair finishes first and the group
is back at $k-1$. The next failure takes $1/((r-k)\lambda)$ on average. Before it there are
$k\mu/((r-k)\lambda)$ repairs on average, and each one adds $\tau_{k-1}$, the time to come back to
$k$ lost copies. The *mean time to data loss* (MTTDL) is the sum of all steps:

```math
\tau_0 = \frac{1}{r\lambda},\qquad
\tau_k = \frac{1}{(r-k)\lambda} + \frac{k\mu}{(r-k)\lambda}\,\tau_{k-1},\qquad
\text{MTTDL} = \sum_{k=0}^{r-1}\tau_k \;\approx\; \frac{\text{MTTF}^r}{r\cdot\text{MTTR}^{\,r-1}}
```

By hand, for $r = 3$, MTTF 5 and MTTR 1: $\tau_0 = 5/3 = 1.67$,
$\tau_1 = 2.5 + 2.5 \cdot 1.67 = 6.67$ and $\tau_2 = 5 + 10 \cdot 6.67 = 71.67$, together 80.0.

Where the approximation comes from, for $r = 2$: the sum is
$\frac{1}{2\lambda} + \frac{1}{\lambda} + \frac{\mu}{2\lambda^2}$. Repairs are much faster than
failures ($\mu \gg \lambda$), so the last term is far bigger than the others, and it equals
$\text{MTTF}^2/(2 \cdot \text{MTTR})$.

`mttdl_exact()` implements the recursion (all terms are positive, so nothing cancels and it stays
accurate when MTTF/MTTR is 10^5, where a generic linear solver loses all precision). The check
confirms it against Monte Carlo (80.0 vs 79.0 for MTTF 5, MTTR 1) and the approximation (5.55e9
years in both).

**Numbers.** Disks fail more often than datasheets suggest: large field studies (Schroeder &
Gibson, FAST 2007) found annual replacement rates of typically 2–4%, so take AFR = 2%
(MTTF ≈ 50 years ≈ 438,000 hours):

| Replicas | MTTR 1 h | MTTR 24 h | MTTR 1 week |
|---|---|---|---|
| 2 | 9.1e-8 | 2.2e-6 | 1.5e-5 |
| 3 | 3.1e-13 | **1.8e-10** | 8.8e-9 |
| 4 | 9.5e-19 | 1.3e-14 | 4.5e-12 |

(Annual probability of losing one replica group, independent failures.) A loss that comes once per
MTTDL on average hits a given year with probability $1 - e^{-T/\text{MTTDL}}$, where $T$ is one
year. For tiny values that is about $T/\text{MTTDL}$: 1 / (5.55 × 10^9) = 1.8 × 10^−10. Repair speed
is as powerful as replica count: with 3 replicas MTTDL scales as $1/\text{MTTR}^2$, so repairing in
1 hour instead of 24 buys almost 3 nines, which is why stores re-replicate from hundreds of peers in
parallel. And multiply by the number of groups: the *expected* chunks lost per year is $N \cdot p$
whatever the correlation, so 10^9 chunks at 1.8e-10 lose ~0.2 chunks a year.

**Correlated failures dominate.** Power events, rack switches and bad firmware take out many
machines at once; Google's study of its storage fleet (Ford et al., OSDI 2010) found that such
failure bursts matter far more than independent-failure models predict. Model it directly: 1%
of a 1,000-node cluster (10 nodes) dies at once.

- With **random placement** of 3 replicas per chunk, a given chunk is lost with probability
  $p = \binom{10}{3}/\binom{1000}{3} = 7.2 \times 10^{-7}$. The chance that *some* one of $N$ chunks
  is lost is $1 - (1-p)^N \approx 1 - e^{-pN}$, the fan-out formula again. With 10,000 chunks it is
  0.7%; with 1 million chunks, $1 - e^{-0.72}$ = **51%**; with 100 million, essentially 100%. With
  enough chunks, every 3-node combination holds some chunk.
- With **copyset placement** (Cidon et al., USENIX ATC 2013: nodes split into fixed groups of 3,
  each chunk stored on one whole group), data is lost only if a whole group dies. There are only 333
  groups to hit: $333 \cdot 7.2 \times 10^{-7}$ = **0.024%** for the same 10-node failure, whatever
  the number of chunks.

![Durability: repair speed and placement](images/durability.svg)

**What to look at:** left, annual loss probability of a replica group vs MTTR: each extra
replica shifts the curve down by roughly MTTF/MTTR (3–5.5 orders of magnitude here), and each
10× faster repair gains $r-1$ decades. Right, the chance that 10 or 20 simultaneous node
failures destroy some chunk: random placement (solid) saturates at 1 beyond ~10^6 (20 failures)
to ~10^7 (10 failures) chunks, copysets (dashed) stay flat at 2.4e-4 and 2.3e-3. The trade-off:
copysets lose data far less often, but lose a whole group at once and repair from fewer peers.
The check verifies both formulas by simulation (5 of 30 nodes failing: 0.109 vs 0.116 and 0.510
vs 0.523 random, 0.023 vs 0.025 copysets).

**"Eleven nines" of durability** (Amazon S3's public design target) means ~10^-11 annual loss
per object: with 10 million objects, one loss every 10,000 years *under the model*. Getting there
takes erasure coding across failure domains, fast parallel repair, checksums and scrubbing
([`../blob_storage/`](../blob_storage/)), plus backups against what no model captures: a
human or a bug deleting every replica at once. Replication faithfully replicates your mistakes.

## 12. Capacity planning and headroom

**The problem:** turn "peak QPS" into a machine count you can defend for the next 12 months.

**The calculation** (`servers_needed`):

1. **Per-machine capacity from a load test:** the throughput at which the latency SLO still
   holds (section 7: with p99 queueing ≤ 5× the service time, one server may run at ~31%, a
   64-way pool at ~99%).
2. **Utilization target** below that knee: 50–70% for latency-sensitive tiers, higher for batch.
3. **Zone loss:** with $z$ availability zones, decide what the survivors may do when one zone
   is gone. There are two defensible policies, and you must say which one you use:
   - **Policy A, keep the SLO-safe utilization after losing a zone:** the $z - 1$ surviving zones
     still run at the target, so total capacity is $z/(z-1)$ of the no-loss fleet: **1.5×** for 3
     zones, **2×** for 2 (`servers_needed(peak, per_server, util, z)`).
   - **Policy B, accept an emergency utilization during a zone loss** (e.g. 85%, above the target
     but below the knee, for the hours a zone is down): the fleet is the larger of "headroom +
     spares" and "the survivors carry peak at 85%", spread evenly across zones
     (`servers_needed(peak, per_server, util, z, 2, 0.85)`, the same rule as `plan()` in
     [`../principal/`](../principal/) section 11).
4. **N+2:** one spare for planned maintenance (a rolling deploy takes machines out) and one for
   an unplanned failure during that maintenance (a common industry convention, discussed in
   Google's SRE book).
5. **Growth and seasonality:** forecast peak at the end of the procurement lead time, not today.

The Twitter-like example (policy A): 69.4k peak read QPS ÷ (2,000 QPS × 0.6) = 58 servers;
3 zones → 3 × ⌈58/2⌉ = 87; N+2 → **89**. 58 servers of work, 89 bought: the ~53% overhead is
the price of surviving a zone outage at peak *without leaving the SLO-safe utilization*, and a
good answer says which failure each spare covers. Under policy B the same tier needs
3 × max(⌈60/3⌉, ⌈69.4k/(2 × 2,000 × 0.85)⌉) = 3 × 21 = **63**.

The two policies side by side, from `./run estimation/estimate` (the check asserts 128 and 90 and
compares both policies with brute force):

```
Capacity after a zone loss: 50,000 QPS peak, 1,000 QPS/server, 60% target, N+2
  3 zones: policy A (survivors stay at 60%)   128 servers, 58% busy after a zone loss
           policy B (survivors may reach 85%)   90 servers, 83% busy after a zone loss
  2 zones: policy A (survivors stay at 60%)   170 servers, 59% busy after a zone loss
           policy B (survivors may reach 85%)  118 servers, 85% busy after a zone loss
```

Policy A: ⌈50k/600⌉ = 84; 3 × ⌈84/2⌉ = 126; + 2 = **128**. Policy B: headroom 84 + 2 = 86 → 29 per
zone; zone loss ⌈50k/(2 × 850)⌉ = 30 per zone → **90** (zone loss binds). Use **policy A** when the
latency SLO must hold during a zone loss (user-facing tiers whose knee is close to the target, or
when a zone outage can last days), and **policy B** when a few hours of degraded p99 during a rare
zone outage is acceptable and 38 servers (42%) is real money; with policy B, pair it with load
shedding and retry budgets, because 83% leaves little room for a retry storm.
[`../principal/`](../principal/) section 11 and its question 7 show both (`plan()` uses B unless you
ask for A); interview designs must name the policy they use.

**Scaling is not linear: Amdahl and the Universal Scalability Law.** `servers_needed` assumes
per-server capacity is constant as you add servers. It is not when servers share something: a lock,
a leader, a hot partition (*contention*, the fraction $\sigma$ of the work that only one server can
do at a time; not the standard deviation of section 8), or must talk to each other pairwise: cache
coherence, gossip, cross-shard queries, all-to-all fan-out (*coherence*, cost $\kappa$ per pair).
Gunther's USL gives the relative throughput of $n$ nodes:

```math
X(n) = \frac{n}{1 + \sigma(n-1) + \kappa\, n(n-1)},
\qquad
n^{\ast} = \sqrt{\frac{1-\sigma}{\kappa}}
```

With $\kappa = 0$ it is Amdahl's law, capped at $1/\sigma$. With $\kappa > 0$ throughput *peaks* at
$n^{\ast}$ and then falls. To see why, turn the formula upside down:
$1/X = (1-\sigma)/n + (\sigma-\kappa) + \kappa n$. The first part shrinks as you add nodes, the last
part grows, and the sum is smallest where the two are equal: $\kappa n^2 = 1-\sigma$.

`estimate.cpp` prints $\sigma = 0.05$, $\kappa = 0.001$: 8 nodes give
$8/(1 + 0.05 \cdot 7 + 0.001 \cdot 56)$ = 5.7×, 32 give 9.0× (the peak, $n^{\ast} = 30.8$), 64 give
**7.8×** and 128 give 5.4× one node (Amdahl alone would still give 15.4× and 17.4×); the check
confirms $n^{\ast}$ against a brute-force search. Fit $\sigma$ and $\kappa$ to throughput measured
at 1, 2, 4, 8 nodes before promising linear scaling, and remove the coherence term (partition so
nodes don't talk to each other) rather than adding nodes past the peak. The Kinesis outage (case
study 13.6) is a coherence term that nobody had estimated.

**Load testing done right:**

- **Open-loop, not closed-loop.** A closed-loop tester (N threads, each waiting for its last
  response) slows down when the server does, so it never sees the queue build ("coordinated
  omission", Gil Tene). An open-loop generator sends at a fixed rate, like real users; only then
  does section 6's hockey stick appear.
- **Test the knee, not the average.** Sweep the arrival rate and plot p99 vs throughput; the
  capacity is where p99 crosses the SLO, not where CPU hits 100%.
- **Run long enough near saturation** (section 6) with production-like request mixes (section 8).
- **Find the first bottleneck**, then the next: pools (Little's law), thread and file limits,
  downstream rate limits, per-host resources that grow with fleet size (case study 13.6).

```mermaid
flowchart TD
    F["Forecast peak QPS<br/>growth + seasonality + events"] --> P["Per-server capacity<br/>open-loop load test at the SLO"]
    P --> U["Utilization target<br/>below the knee, 50-70 percent"]
    U --> Z["Zone loss<br/>A: x z/(z-1)<br/>B: survivors at 85 percent"]
    Z --> N["N+2 spares"]
    N --> B["Buy / reserve<br/>lead time"]
    B --> M["Measure in production<br/>utilization, p99, saturation"]
    M --> F
```

**When not to over-provision:** stateless tiers with fast autoscaling need less static
headroom (scale *and* shed load); batch and async work can run at 90%+ with queues absorbing
peaks ([`../messaging/`](../messaging/)). Static headroom matters where scaling is slow:
databases, stateful services, GPU fleets.

## 13. Case studies

### 13.1 Google: "The Tail at Scale"

- **Context:** Google's interactive services (web search and others) fan each query out to
  hundreds or thousands of leaf servers.
- **Problem:** rare leaf slowness becomes common root slowness. The paper's example: a server with
  a 1-in-100 chance of a 1 s response, behind a 100-way fan-out, makes 63% of requests take over a
  second (section 9.2). In a measured service the p99 was 10 ms for one random leaf, 140 ms for
  all leaves and 70 ms for 95% of them: the slowest 5% of leaves caused half of the root's p99.
- **What they did:** made requests tail-tolerant instead of leaves perfect: hedged and tied
  requests, micro-partitions, selective replication, latency-induced probation, good-enough results,
  canary requests (section 9.3, toy versions in `tail.hpp`). In a Bigtable benchmark reading 1,000
  keys from 100 servers, hedging after 10 ms cut the p99.9 from 1,800 ms to 74 ms for 2% more
  requests.
- **Trade-off / what it cost:** extra load, cancellation logic, idempotency requirements; useless
  when slowness is correlated across replicas.
- **Lesson for your interviews:** "With fan-out $n$ the request's p99 is the leaf's
  $0.99^{1/n}$ quantile (p99.99 for $n = 100$), so I design for the leaf's p99.99 or hedge with
  a budget."
- **Source:** Jeffrey Dean and Luiz André Barroso, "The Tail at Scale", Communications of the
  ACM, 2013.

### 13.2 Amazon and Google: latency costs money (widely cited claims)

- **Context:** large e-commerce and search sites A/B-test artificial delays.
- **Problem:** is 100 ms worth engineering effort, or invisible to users?
- **What they did:** the most-quoted results come from talks: Greg Linden (ex-Amazon) reported
  that each 100 ms of added latency cost Amazon about 1% of sales, and Marissa Mayer reported
  (Web 2.0, 2006) that a Google results page about 0.5 s slower lost about 20% of traffic.
  Google later published a controlled experiment in which injected delays of 100–400 ms reduced
  searches per user by a fraction of a percent, an effect that lingered after the delay was
  removed.
- **Trade-off / what it cost:** latency budgets constrain features (more backends, bigger pages);
  the sensitivity differs per product.
- **Lesson for your interviews:** say "widely cited", treat it as directional, and turn it into a
  per-hop latency budget on a high percentile, not on the mean (section 15 says which one).
- **Source:** Greg Linden, "Geeking with Greg" blog and "Make Data Useful" slides (2006); Marissa
  Mayer at Web 2.0 Summit (2006), as widely reported; Jake Brutlag, "Speed Matters for Google Web
  Search", Google (2009).

### 13.3 Google: Jeff Dean's numbers and the thumbnail estimate

- **Context:** Google infrastructure design in the 2000s (GFS, Bigtable, MapReduce).
- **Problem:** choosing between designs before building them.
- **What they did:** Dean's talks popularised the latency table (`LATENCY_CLASSIC` in
  `estimate.hpp`) and the habit of back-of-the-envelope comparisons, e.g. 30 thumbnails read
  serially from disk ~560 ms vs in parallel ~18 ms (section 2).
- **Trade-off / what it cost:** the numbers age (section 2's modern column); the habit doesn't.
- **Lesson for your interviews:** "Let me compare the two designs on the back of an envelope",
  then three lines of arithmetic, is one of the strongest signals you can give.
- **Source:** Jeff Dean, "Designs, Lessons and Advice from Building Large Distributed Systems",
  LADIS keynote, 2009.

### 13.4 Twitter: the tweets-per-second record

- **Context:** Twitter in 2013: roughly 500 million tweets a day, ~5,700 per second on average.
- **Problem:** traffic follows world events; earlier spikes (e.g. the 2010 World Cup) had brought
  the "Fail Whale".
- **What they did:** after moving from a Ruby monolith to JVM services, Twitter absorbed a record
  143,199 tweets per second on 3 August 2013 (a TV airing of "Castle in the Sky" in Japan), about
  **25× the average**, without downtime.
- **Trade-off / what it cost:** a multi-year re-architecture and permanent spike headroom.
- **Lesson for your interviews:** state your peak factor and why (×2–3 diurnal, ×10–30 for
  event-driven products), and absorb spikes with queues and caches rather than 25× hardware.
- **Source:** Raffi Krikorian, "New Tweets per second record, and how!", Twitter Engineering
  blog, 2013.

### 13.5 Stack Overflow: a top website on a handful of servers

- **Context:** one of the most visited developer sites, with a publicly documented architecture.
- **Problem:** serve hundreds of millions of requests a day with a small team.
- **What they did:** scaled *up*: in 2016, roughly nine web servers and a couple of SQL Server
  clusters (plus a few Redis, search and tag-engine boxes) served on the order of 200 million
  HTTP requests a day at low CPU. The arithmetic: 200 M/day ≈ 2,300 req/s, ~250 per web server,
  with short service times from heavy caching (section 6: short service times at low
  utilization mean low latency).
- **Trade-off / what it cost:** big machines, less elasticity, care in every query, fewer failure
  domains.
- **Lesson for your interviews:** do the arithmetic before reaching for sharding; "this fits on a
  few machines" is often the best answer.
- **Source:** Nick Craver, "Stack Overflow: The Architecture - 2016 Edition", blog, 2016.

### 13.6 AWS Kinesis, November 2020: a resource that grew with the fleet (postmortem)

- **Context:** the Kinesis Data Streams front-end fleet in us-east-1, on which CloudWatch,
  Cognito and other services depend.
- **Problem:** every front-end server kept an OS thread per other front-end server. Adding
  capacity pushed servers over the OS thread limit; they could not build their shard maps, and
  recovery took many hours because servers had to be restarted gradually.
- **What they did:** moved to fewer, larger servers, alarmed on thread usage, raised limits and
  accelerated cellularization.
- **Trade-off / what it cost:** a long multi-service outage.
- **Lesson for your interviews:** estimate every per-host resource that grows with fleet size
  ($O(N)$ per host is $O(N^2)$ in total), and ask what happens when you *add* capacity.
- **Source:** AWS, "Summary of the Amazon Kinesis Event in the Northern Virginia (US-EAST-1)
  Region", November 2020.
- **Full analysis:** [`case_studies/postmortems.md`, incident 12](../case_studies/postmortems.md#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25): timeline, contributing factors and every fix.

### 13.7 AWS us-east-1, December 2021: congestion kept alive by retries (postmortem)

- **Context:** AWS internal services run on an internal network linked to the main AWS network.
- **Problem:** an automated scaling activity triggered unexpected behavior in many internal
  clients; a surge of connections overwhelmed the devices between the networks, and the
  resulting latency and errors caused more connection attempts and retries, which kept them
  congested: a queue near 100% utilization (section 6) fed by its own retries. Monitoring of
  the internal network was impaired too, slowing diagnosis.
- **What they did:** moved traffic off the congested devices, disabled the triggering scaling
  activity and fixed the latent issue in the clients' back-off behavior.
- **Trade-off / what it cost:** hours of degraded service for many AWS services in the region.
- **Lesson for your interviews:** utilization near 1 plus retries is unstable: cap retries
  (budgets, jitter), shed load before the knee ([`../reliability/`](../reliability/)), and keep
  monitoring off the failure path.
- **Source:** AWS, "Summary of the AWS Service Event in the Northern Virginia (US-EAST-1)
  Region", December 2021.
- **Full analysis:** [`case_studies/postmortems.md`, incident 17](../case_studies/postmortems.md#17-aws-network-congestion-sustained-by-retries-2021-12-07): timeline, contributing factors and every fix.

## 14. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Estimation | Computes QPS and storage correctly | Names the dominant cost and the most sensitive assumption | Turns the estimate into a decision and a trigger to revisit it ("re-shard at X") |
| Latency | Quotes averages, maybe p99 | Percentiles, fan-out math, a per-hop budget | Designs tail tolerance (budgeted hedging, partial results) into the product contract |
| Capacity | Peak / per-server QPS | Utilization target from the SLO, zone loss, N+2 | Headroom vs autoscaling vs load shedding as a cost curve, per tier |
| Availability | Multiplies nines | Spots shared dependencies and correlated failures | Engineers independence (cells, regions) and sets SLOs per customer |
| Cost | Counts servers | \$/request, egress | 3-year unit economics; which tier to optimize first |

- **The question behind the question.** "How many servers?" asks "do you know what dominates?".
  Name the bottleneck (connections, egress, fan-out writes) before the count.
- **Headroom is a product decision.** 89 servers for 58 servers of work (section 12) is a 53%
  premium for surviving a zone loss at peak; say which services need it and which can degrade
  instead (serve stale, shed low-priority traffic).
- **Utilization targets age.** A service fine at 60% runs at 86% after two quarters of 20%
  growth (60% × 1.2²), and its mean latency roughly triples (2.5× → 7.4× the service time).
  Tie capacity reviews to the knee, not to the calendar.
- **Big pools are cheaper but share fate** (section 7). The org version: one platform cluster
  runs hotter and cheaper than ten team-owned ones, with a bigger blast radius.
- **Every nine has a price.** 99.9% → 99.99% means automatic failover, multi-zone state and
  on-call changes; check that 7.9 fewer hours a year (8.76 h → 53 min) are worth it and that
  dependencies allow it.
- **Cost math.** At an assumed \$0.05/GB, example 3's 104 Tb/s of egress is ~1.1 EB/day ≈
  \$56 M/day at list price: that is why video companies build CDNs and peer with ISPs. The
  estimate *is* the business case.

## 15. Practical tips, debugging and common interview mistakes

- **Write assumptions next to the numbers** and keep one or two significant digits, in powers
  of ten: 2 × 10^8 users × 10 = 2 × 10^9 requests/day ≈ 2 × 10^4 QPS.
- **Sanity-check against anchors:** a server does 10^3–10^5 simple req/s, an NVMe SSD a few
  GB/s and 10^5+ IOPS, a 10 Gb/s NIC ~1 GB/s.
- **Budget latency per hop, but never add p99s.** Means add up over sequential hops; percentiles
  don't. Take a 200 ms p99 SLO over 4 hops of 50 ms each. If every hop meets its 50 ms only at the
  p99, a request meets at least one slow hop with probability $1 - 0.99^4$ = 3.9%, not 1%. Hold each
  hop to 50 ms at about its p99.75 ($0.99^{1/4} = 0.9975$), or measure the end-to-end p99.
- *p99 doubled but CPU only went from 60% to 80%:* the hockey stick (time in system 2.5× → 5× the
  service time).
- *Throughput plateaued while latency grew:* a pool is full; throughput = in-flight / latency.
- *Average is fine, users complain:* look at p99.9 and fan-out.
- *Load test said 10k QPS, production melts at 6k:* closed-loop testing, a different request mix
  (more variance), or a test too short to reach steady state near saturation.
- **Interview mistakes:** sizing for the average; forgetting replicas; bits vs bytes; planning at
  100% utilization; "add a replica" without asking about independence; averaging percentiles;
  ten minutes of precision instead of two minutes of conclusions.

## 16. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Convert 1 billion requests per day to average and peak QPS.
   <details><summary>Answer</summary>

   10^9 / 86,400 ≈ 11,600 QPS (≈ 10^4 with the 10^5 s/day rule, 14% low). Diurnal peak ×2–3 ≈ 23–35k
   QPS; for event-driven traffic say so and use a larger factor.

   **Follow-up:** Your product is global, not one region. How does the peak factor change? —
   Overlapping time zones flatten the global curve (peak/average closer to 1.3–2×), but each region
   still sees its own local evening peak of 2–3×. Size every region for its local peak plus the
   traffic it absorbs when a neighbouring region fails, not for the flattened global average.

   </details>
2. [Senior] How long does it take to read 1 GB sequentially from memory, an NVMe SSD and a hard disk?
   <details><summary>Answer</summary>

   Memory (~10–20 GB/s): 50–100 ms. NVMe (~3–5 GB/s): 0.2–0.3 s. HDD (~200 MB/s): ~5 s. A random
   4 KB read: ~100 ns, ~50–100 µs, ~5–10 ms.

   **Follow-up:** Now read the same 1 GB as random 4 KB blocks from NVMe. Still 0.3 s? — No: 250,000
   reads issued one at a time at ~80 µs each take ~20 s. NVMe reaches its throughput only with deep
   queues; at ~500k IOPS with many reads in flight (async I/O, io_uring, parallel workers) it is
   ~0.5 s. Either issue I/O in parallel or lay the data out sequentially.

   </details>
3. [Senior] What is the minimum round trip between New York and London, and why can't software beat it?
   <details><summary>Answer</summary>

   ~5,570 km at ~200 km/ms in fiber: 2 × 5,570 / 200 ≈ 56 ms (real paths ~70–80 ms). Physics:
   only moving data closer (replicas, CDNs) helps.

   **Follow-up:** A trading firm needs New York to London in under 25 ms one way. Possible? — Not
   over fiber: the floor is ~28 ms one way on the great-circle path, and real cables are longer.
   Radio propagates in air at almost c (~19 ms for 5,570 km), which is why latency-sensitive traders
   have used microwave links over land and shortwave radio across oceans; no software change helps.

   </details>
4. [Senior] State Little's law and size a thread pool for 5,000 QPS at 40 ms latency.
   <details><summary>Answer</summary>

   L = λW = 5,000 × 0.04 = 200 in flight, so ≥ 200 threads plus burst headroom (Erlang C). If a
   dependency slows to 400 ms you need 2,000: use async I/O and timeouts.

   **Follow-up:** The p50 is 40 ms but the p99 is 400 ms. Do you size the pool on the p50? —
   Little's law needs the mean, which a heavy tail pulls up (say 60 ms → 300 in flight on average),
   and the number in flight fluctuates around that mean. Size for the mean plus a margin that grows
   like the square root of the load (section 7), and cap the tail with timeouts, because a slow
   dependency multiplies concurrency.

   </details>
5. [Staff] Derive the mean time in system of an M/M/1 queue.
   <details><summary>Answer</summary>

   Balance $\lambda P_n = \mu P_{n+1}$ gives $P_n = (1-\rho)\rho^n$, so $L = \rho/(1-\rho)$ and, by
   Little, $W = 1/(\mu-\lambda) = (1/\mu)/(1-\rho)$; $W_q = \rho/(\mu-\lambda)$. Time in system is
   exponential, so p99 = $\ln(100)/(\mu-\lambda)$.

   **Follow-up:** Add a finite buffer of K requests (drop when full). What changes? — M/M/1/K:
   $P_n = (1-\rho)\rho^n/(1-\rho^{K+1})$ for $n \le K$, it is stable at any load, latency is bounded by
   about $K/\mu$, and the price is a drop probability $P_K$. That is the queue-length cap in
   [`../reliability/`](../reliability/): trade unbounded latency for explicit rejections.

   </details>
6. [Senior] A service has a 2 ms service time at 90% utilization. Mean and p99 latency (M/M/1)?
   <details><summary>Answer</summary>

   W = 2 / (1 − 0.9) = 20 ms; p99 ≈ 4.6 × 20 = 92 ms. At 50% load: 4 ms and 18 ms.

   **Follow-up:** The same load runs on one 8-core server with a shared run queue (M/M/8 at 90%).
   Recompute. — Erlang C gives P(wait) = 0.70 and a mean wait of 0.88 service times, so the mean
   latency is ~3.8 ms instead of 20 ms and the p99 queueing delay ~11 ms. Pooling, not the
   utilization number, decides how hot you can run.

   </details>
7. [Senior] Why does latency explode near 100% utilization even though the server isn't full?
   <details><summary>Answer</summary>

   Waiting comes from variability: bursts build a queue that only spare capacity (1 − ρ) can
   drain. Drain time scales as 1/(1−ρ): at 95% a burst takes 4× longer to clear than at 80%, and
   bursts overlap.

   **Follow-up:** Then why not run everything at 50%? — Because 50% instead of 80% is 1.6× the
   fleet. Big pools tolerate 80–95% (Erlang C), batch tiers run at 90%+ behind queues, and only
   small, latency-critical pools need low targets: compute the target per tier from the SLO with
   `max_load_for_slo`, not one number for the company.

   </details>
8. [Staff] Four servers at 80%: separate queues or one shared queue? Quantify.
   <details><summary>Answer</summary>

   Separate M/M/1 queues wait 4.0 service times; one M/M/4 queue waits 0.75 (Erlang C, P(wait) =
   0.60): no server idles while another has a line. Keep separate queues only for isolation or
   very heterogeneous work.

   **Follow-up:** A truly shared queue lives in one place and becomes a bottleneck. What do you do
   in a real fleet? — Approximate it: least-outstanding or power-of-two-choices balancing sends work
   to a short queue without global state ([`../networking/`](../networking/) section 8), and work
   stealing does the same between cores. P2C gets most of the pooling benefit with stale
   information.

   </details>
9. [Senior] What is Erlang C and where would you use it at work?
   <details><summary>Answer</summary>

   P(an arrival waits) in M/M/c with load $a = \lambda/\mu$; $W_q = C/(c\mu - \lambda)$. Sizing
   connection, worker or GPU pools: 2,000 queries/s at 5 ms (a = 10) needs ~15–17 connections for
   P(wait) of 3–10%.

   **Follow-up:** Erlang C assumes callers wait forever. Your clients time out after 100 ms. — That
   is Erlang A (abandonment). Worse, a timed-out request the server still executes is pure waste, so
   goodput collapses near saturation; propagate deadlines and drop expired requests at dequeue so
   the pool only works on requests that can still succeed.

   </details>
10. [Staff] Two services have the same mean service time and load, but one is much slower. Why?
    <details><summary>Answer</summary>

    Kingman: $W_q \approx \frac{\rho}{1-\rho} \cdot \frac{c_a^2 + c_s^2}{2} \cdot E[S]$.
    Service-time variance or bursty arrivals multiply the wait: at 80%, cv 0 → 2, cv 1 → 4, cv 2 →
    10 service times.

    **Follow-up:** How do you get $c_a$ and $c_s$ from production? — $c_s$ from per-request service
    time (handler time without queueing, from traces); $c_a$ from inter-arrival times at fine
    resolution (per-second counts hide sub-second bursts). Plug them into Kingman to predict the
    wait at the target load, then confirm with an open-loop load test.

    </details>
11. [Senior] Why does M/D/1 wait exactly half as long as M/M/1?
    <details><summary>Answer</summary>

    Pollaczek-Khinchine: $W_q = \frac{\rho}{1-\rho} \cdot \frac{1 + c_s^2}{2} \cdot E[S]$; for the
    middle factor, deterministic $c_s = 0$ gives ½ and exponential $c_s = 1$ gives 1. In words: you
    arrive on average in the middle of a fixed service, but an exponential one has no memory, so a
    whole mean service is still left. The check measures a ratio of 0.48 on the same arrivals.

    **Follow-up:** So should you make every request take the same time? — You can't, but you can
    shrink $c_s$: cap work per request (pagination, chunking), move rare heavy operations to their
    own queue, avoid GC pauses. And remember arrivals: P-K assumes Poisson; bursty clients
    ($c_a > 1$) can undo the gain.

    </details>
12. [Senior] Why is the average a bad latency metric? Give a counterexample.
    <details><summary>Answer</summary>

    Latency is skewed and often bimodal: with 98% of calls ~10 ms and 2% ~1 s, the mean is ~30 ms
    (almost no call takes that long) and the p99 ~950 ms, 32× the mean. Report p50/p99/p99.9; never
    average percentiles.

    **Follow-up:** You must show one p99 for 200 servers on a dashboard. How? — Merge histograms
    (fixed log buckets, HDR, t-digest): add bucket counts across servers and take the percentile of
    the merged histogram. Averaging 200 per-server p99s is wrong in both directions
    ([`../observability/`](../observability/)).

    </details>
13. [Staff] A request fans out to 100 leaves, each slow with probability 1%. What fraction of requests is slow, and what is the request p99?
    <details><summary>Answer</summary>

    $1 - 0.99^{100}$ = 63%. The request's q-quantile is the leaf's $q^{1/n}$ quantile, so request
    p99 = leaf p99.99.

    **Follow-up:** The leaves are correlated: a shared dependency or a synchronized GC makes many
    leaves slow at once. Now what? — The formula no longer holds: slow requests are rarer than
    $1-(1-p)^n$ predicts but, when they happen, hedging to another replica does not help because it
    shares the cause. Measure the request-level tail directly, stagger compactions and GC so at most
    one replica per shard is in a slow mode, and return good-enough results from 95–99% of leaves.

    </details>
14. [Staff] What is a hedged request, how do you pick the delay, and what does it cost?
    <details><summary>Answer</summary>

    If the first copy hasn't answered after d, send a second to another replica and take the
    first answer. Pick d just above the fast mode (e.g. p95); extra load ≈ P(latency > d) = 5%.
    Here: p99 952 → 32 ms. Reads/idempotent calls only.

    **Follow-up:** Latency shifts during the day. How do you keep d right? — Track a recent
    per-backend p95 (sliding histogram) and hedge at it with a floor, and put a token-bucket hedge
    budget on top so extra load stays bounded even when the distribution shifts. Cancel the losing
    copy to recover its work.

    </details>
15. [Staff] When does hedging make latency worse?
    <details><summary>Answer</summary>

    Near saturation, because every hedge is a full extra request: the servers carry
    $\rho_{\text{eff}} = \rho(1 + h)$. In the module's 20-server cluster, unbudgeted hedging at the
    p95 tips into a storm from about 70% load: almost every request then gets hedged,
    $\rho_{\text{eff}} \approx 2\rho$ (1.70 at 85%), there is no steady state, and the p99 grows
    with the length of the run (1.7 s after 60k requests, 9.1 s after 240k). Hedging also fails
    when slowness is correlated across replicas. Fixes: a hedge budget (5% → $\rho_{\text{eff}}$ =
    0.89 run-average at 85%), tied requests with cancellation, no hedging above a load threshold.

    **Follow-up:** During an incident the budget is exhausted. Which requests should still get
    hedges? — Spend it by value: interactive before batch, requests closest to their deadline, the
    highest-priority tenants. Make the budget load-aware (shrink it as utilization rises) exactly
    like a retry budget, because the incident is when spare capacity is scarcest.

    </details>
16. [Senior] How much downtime per 30-day month do 99.95% and 99.99% allow?
    <details><summary>Answer</summary>

    43,200 min × 0.0005 = 21.6 min; × 0.0001 = 4.32 min. Per year: 4.38 h and 52.6 min.

    **Follow-up:** You promised 99.99% monthly and lost 6 minutes on day 1. What now? — The month's
    budget (4.32 min) is gone, so the error-budget policy applies: freeze risky launches and spend
    engineering on the cause. Also check who was affected (one region? one customer?). A rolling
    28-day window does not shrink the bad day's weight: it removes the calendar reset (a bad day on
    the 30th is forgiven two days later and one on the 1st blocks you for a month; in a rolling
    window every incident counts for exactly 28 days), so the freeze lifts on a predictable date.
    What limits one incident's weight is how you count it:
    a request-based SLI (bad requests / total) charges a partial or one-region outage only for the
    traffic it actually failed, where "minutes down" charges it in full.

    </details>
17. [Principal] Leadership wants 99.95% for a service with 20 hard dependencies at 99.95% each. What do you
    do?
    <details><summary>Answer</summary>

    First the arithmetic: 0.9995^20 ≈ 99.0% (~87 h/year down) if failures are independent and
    nothing degrades gracefully, so the target is impossible as designed. Then the levers: make
    most dependencies soft (cache with stale-if-error, queue writes, hide a feature), require
    99.99% from the few that stay hard, add redundancy where a dependency fails independently, and
    contain blast radius with cells so one failure touches a fraction of users.

    **Follow-up:** Two of those dependencies belong to other orgs that won't commit to 99.99%. —
    Design around them rather than negotiate forever: serve stale data, queue mutations, degrade the
    feature, and write their SLO into your dependency budget explicitly. Bring that budget to the
    SLO negotiation: "with your 99.9% our ceiling is X unless we decouple" turns a dispute into an
    engineering plan.

    </details>
18. [Staff] Two replicas at 99% each give 99.99%. When is that wrong?
    <details><summary>Answer</summary>

    When failures are correlated: a shared DB, DNS, config, deploy, region or bad input. With
    one 99.9% DB behind both, the truth is 99.89%: 11× the downtime of the claimed 99.99% (9× vs
    the diagram formula's 99.988%, section 10.3). Engineer independence before claiming it.

    **Follow-up:** How do you find hidden shared dependencies in a system you inherited? — Build the
    dependency graph from traces and configs, then test it: game days and fault injection that take
    down DNS, the config service, a zone or the deploy pipeline. Past incidents with simultaneous
    failures in "independent" components are the cheapest signal.

    </details>
19. [Staff] Annual data-loss probability of one 3-replica group with a 2% AFR and 24 h repair?
    <details><summary>Answer</summary>

    MTTF ≈ 438,000 h; MTTDL ≈ MTTF³/(3·MTTR²) ≈ 4.9e13 h ≈ 5.55e9 years; annual loss ≈ 1.8e-10 per
    group (3e-13 with 1 h repair). Correlated failures dominate in practice.

    **Follow-up:** Disks from one batch share a firmware bug, so failures are correlated. Now what?
    — The independent model is off by orders of magnitude. Mix vendors and batches inside each
    replica group, place copies in different failure domains, stagger firmware rollouts, and keep
    repair fast; then the dominant risks are software and operators, which only backups and delayed
    deletion cover.

    </details>
20. [Staff] Why are simultaneous multi-node failures so dangerous with random replica placement?
    <details><summary>Answer</summary>

    With many chunks, almost every r-node subset holds some chunk, so losing any r nodes loses
    data (10 of 1,000 nodes, 10^6 chunks: 51%). Copysets cut that to 0.024%, at the cost of
    slower repair and bigger, rarer losses.

    **Follow-up:** Copysets make loss rarer but bigger. When would you still choose random
    placement? — When repair speed dominates: random placement re-replicates a dead node from
    hundreds of peers in parallel, copysets from a few. Cidon et al. trade the two with a scatter
    width; choose by the number of loss events your customers can tolerate versus the size of each.

    </details>
21. [Senior] How many servers for 70k peak QPS at 2k QPS per server in 3 zones?
    <details><summary>Answer</summary>

    At 60% target: 70,000 / 1,200 → 59. Policy A (survivors stay at 60%, section 12): 3 × ⌈59/2⌉
    = 90; N+2 → **92**. Policy B (survivors may reach 85%): 3 × max(⌈61/3⌉, ⌈70k/(2 × 2k ×
    0.85)⌉) = 3 × 21 = **63**. State the utilization target, the zone policy and the spares.

    **Follow-up:** The 70k peak lasts one hour a day. Do you still run 92 servers all day? — For a
    stateless tier, run the base and autoscale into the peak. But zone loss at peak needs capacity
    within seconds, and scaling takes minutes: keep the zone-loss headroom static only if the SLO
    can't absorb minutes of degradation, otherwise shed low-priority traffic while new capacity
    boots.

    </details>
22. [Staff] What is coordinated omission?
    <details><summary>Answer</summary>

    A closed-loop tester waits for each response before sending the next, so a server stall is
    recorded once instead of for every request that should have arrived during it, hiding
    queueing. Use open-loop load at a fixed rate and measure from the intended send time.

    **Follow-up:** Your tool "corrects" for coordinated omission. Is that enough? — The correction
    back-fills synthetic samples assuming a fixed send interval; it approximates what an open-loop
    generator measures directly. Prefer open-loop load with enough generator headroom (verify the
    generator is not the bottleneck) and latency measured from the intended send time.

    </details>
23. [Principal] The p99 SLO is 100 ms, the service runs at 45% and finance wants 80%. Your answer?
    <details><summary>Answer</summary>

    Quantify the knee: one queue's mean goes from 1.8× to 5× service time, but a big pool
    (Erlang C) may be fine at 80%. Measure p99 vs load open-loop, then offer levers: bigger
    pools, lower variance, load shedding, and a per-tier target with the saving and the risk
    stated.

    **Follow-up:** It is a 4-server pool and 5% of requests are 10× heavier. Does 80% still work? —
    Probably not: a small pool has a low knee (section 7), and the mix raises $c_s$ to about 1.4, or
    2.2 if each kind is exponential (section 8). Split the heavy requests into their own pool (a
    bulkhead) so the main pool's variance drops, compute `max_load_for_slo` per pool, and offer
    finance 80% on the big, smooth pool rather than everywhere.

    </details>
24. [Principal] Should a new product promise 99.99%?
    <details><summary>Answer</summary>

    Only if users need it and the architecture can deliver: 4.3 min/month means automatic
    failover, multi-zone state and no hard dependency below 99.99%. Start with an SLO you can
    measure and meet (often 99.9%), spend the error budget, tighten with data.

    **Follow-up:** Sales wants a contractual 99.99% SLA with credits. Who pays? — Price the nines:
    multi-zone or multi-region state, on-call and slower launches cost real money. Keep the external
    SLA below the internal SLO (e.g. SLA 99.9%, SLO 99.95%), cap credits, and sell 99.99% as a
    premium tier only if the architecture already measures it.

    </details>
25. [Principal] Traffic will double next year. Walk through the capacity plan.
    <details><summary>Answer</summary>

    Forecast peak (seasonality, events) at the end of the lead time; re-measure per-server
    capacity at the SLO; find the first bottleneck (pools, DB writes, O(N) per-host resources);
    apply utilization target, zone loss and N+2; check stateful tiers and cost; decide optimize
    vs buy; alert on utilization vs the knee.

    **Follow-up:** The tier is GPUs with a 9-month lead time and the forecast could be off by 2×. —
    Plan a range, not a point: reserve the base case, keep options for the upside (on-demand or
    burst providers, a smaller model, queueing with longer waits), and set triggers ("order more if
    week-over-week growth exceeds X"). Revisit monthly; the cost of being short and of being long
    are asymmetric, so say which you are optimizing.

    </details>
26. [Staff] You doubled a cluster from 32 to 64 nodes and throughput *fell*. What happened and what do
    you do?
    <details><summary>Answer</summary>

    A coherence cost: some work grows with pairs of nodes (gossip, cache invalidation to every peer,
    cross-shard fan-out, per-peer connections or threads). The USL
    $X(n) = n / (1 + \sigma(n-1) + \kappa n(n-1))$ peaks at $n^{\ast} = \sqrt{(1-\sigma)/\kappa}$;
    with $\sigma = 0.05$, $\kappa = 0.001$ that is ~31 nodes, and 64 nodes give 7.8× one node vs
    9.0× at 32. Fit $\sigma$ and $\kappa$ from measurements at a few sizes, then remove the pairwise
    term (partition, cells, hierarchical fan-out) instead of adding nodes; shrinking back is the
    short-term mitigation.

    **Follow-up:** You partitioned away the pairwise traffic, but one global lock remains ($\sigma$
    = 0.05). What is the ceiling? — Amdahl: at most $1/\sigma$ = 20× however many nodes, and 64
    nodes give 64 / (1 + 0.05 × 63) = 15.4×. The next step is removing the serial section (shard the
    lock, make it per partition), not adding nodes.

    </details>

## 17. Exercises

1. **Break it (queueing).** In `fcfs_waits` (`queue_sim.hpp`), in the branch for one server, change
   `std::max(t.arrivals[i], free_at)` to `free_at`. Predict which check fails and why (the server
   may never idle), then run `./run estimation/estimation_check`.
   <details><summary>Observed</summary>

   7 of 32 lines fail, all in check section 2: "fast FCFS recursion == discrete-event simulator"
   (max |diff| 5.1e+03), both M/M/1 lines (Wq −31,352 vs 1.00 at ρ = 0.5), "M/D/1 wait == half of
   M/M/1", "M/G/1 with service cv = 2", "G/G/1 at rho 0.9 == Kingman" and "pooling" (its separate
   M/M/1 side reports a wait of −10,440). With `start = free_at` a customer who arrives at an idle
   server starts at the moment the server became free, i.e. *before it arrived*, so waits go
   negative and the error accumulates with every idle period. The lines that only use `c > 1`
   (Erlang C, `max_load_for_slo`) or `event_sim` (Little's law, LIFO) still pass: they never reach
   the `c == 1` branch, which is why the recursion is checked against an independent simulator.

   </details>
2. **Break it (tail).** In `p_any_slow` (`tail.hpp`), use the union bound `std::min(1.0, p * n)`.
   Which fan-out row fails, by how much, and when is the union bound good enough?
   <details><summary>Observed</summary>

   One line fails: "P(fan-out hits a slow leaf) == 1 - (1 - p)^n", with n = 100 at 63.2% simulated
   vs 100.0% from the bound; n = 1 and n = 10 are within tolerance (the exact value at n = 10 is
   9.6%, the bound 10.0%). The bound counts the overlap of two slow leaves twice. There are
   $n(n-1)/2$ pairs of leaves, and both leaves of a pair are slow with probability $p^2$, so the
   error is about $(np)^2/2$: fine while $np$ is below 0.1 and useless once $np$ approaches 1.

   </details>
3. **Break it (durability).** In `mttdl_exact` (`availability.hpp`), drop the
   `(repair[k] / fail[k]) * tau` term. Which checks fail? Say in one sentence what the term
   represents.
   <details><summary>Observed</summary>

   Two lines fail: "MTTDL: absorbing Markov chain == Monte Carlo" (9.2 vs 79.0 in the accelerated
   case) and "MTTDL ~ MTTF^3 / (3 MTTR^2)" (91.7 years vs 5.55e9 years at AFR 2%, MTTR 24 h). The
   term is the time spent climbing back up after a repair wins the race: without it the model
   assumes every failure is followed by the next one, i.e. repair never happens, which is why the
   result collapses to roughly the sum of the three failure times.

   </details>
4. **Extend: M/M/c/K.** Add a finite waiting room to `event_sim` (drop arrivals when the system
   holds K customers). Success criteria, each as a check over ≥ 100,000 arrivals: with no waiting
   room (K = c) the drop fraction equals `erlang_b(c, a)` within 2% relative (**22.8%** for c = 4,
   a = 3.2); M/M/1/10 at ρ = 0.8 drops $(1-\rho)\rho^{K}/(1-\rho^{K+1})$ = **2.35%** (±0.2 points);
   and K = ∞ reproduces the existing M/M/4 line (Wq **0.746**, P(wait) **0.596**).
5. **Extend: priorities.** Add two non-preemptive priority classes to `event_sim`. Success criteria
   at ρ = 0.8 with half the load in each class (exponential service, mean 1): class 1 waits **1.33**
   and class 2 **6.67**, both within 5%, and the load-weighted mean equals FCFS's **4.00** within 3%
   (the conservation law); report each class's p99. The formula is Cobham's
   $W_k = W_0/((1-\sigma_{k-1})(1-\sigma_k))$. Here $\sigma_k$ is the load of the classes 1 to $k$
   together ($\sigma_0 = 0$, $\sigma_1 = 0.4$, $\sigma_2 = 0.8$), and $W_0 = 0.8$ is the mean rest
   of the service that an arrival finds in progress.
6. **Extend: tied requests.** In `cluster_sim`, enqueue both copies and remove the other when one
   starts service. Success criteria: extra work ≤ 1% at every load (a cancelled copy never
   runs); stable at 85% load ($\rho_{\text{eff}} \le 0.86$ and mean latency growing < 2× over
   the run, the same test as the budgeted-hedging check, where unbudgeted hedging reaches 1.70);
   and a table of p99 at 30/70/85% next to section 9.4's no-hedge (19.2/46.2/72.4 ms) and hedged
   (9.8/34.0/unbounded ms) rows, with one sentence on why tied requests cannot cut the
   service-time tail at 30% load but do cut queueing at 85%.
7. **Extend: retries.** Add timeouts and up to 3 retries to `cluster_sim`. Run 70% load, a 2 s
   spike to 120%, then 70% again for 20 s. Success criteria: without a budget,
   $\rho_{\text{eff}}$ stays above 1 for the rest of the run after the spike ends (metastable);
   with a 10% retry budget, $\rho_{\text{eff}} \le 0.77$ (= 0.7 × 1.1) within 5 s after the spike
   and the p99 returns within 2× of the pre-spike p99 (46.2 ms at 70% in section 9.4)
   ([`../reliability/`](../reliability/)).
8. **Extend: coordinated omission.** Write a closed-loop load generator (N threads, each waiting
   for its response, then thinking for Z) for the M/M/1 simulator. Success criteria: with N = 1
   and Z = 0.25 the throughput is **0.8** of capacity and the measured p99 is **ln 100 = 4.6**
   service times (no request ever queues), while open loop at the same throughput gives
   **23.0** (the check's M/M/1 p99 line): a 5× under-statement; show how N must grow before the
   closed loop sees any of the queue.
9. **Extend: a fourth example.** Add `url_shortener()` to `estimate.hpp` with
   [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md)'s assumptions (100 M new
   links/day, 100 clicks per link, ×3 peak, 500 B per stored link, 200 B per click event). Success
   criteria: the `Calc` rows reproduce the interview's numbers within 1%: **1,157** writes/s average
   and ~**3,500** peak, **115,741** redirects/s average and ~**350,000** peak, **50 GB/day** of
   links and **2 TB/day** of click events; add a check like "worked examples == hand arithmetic".
10. **Design: an LLM endpoint.** For [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md):
    1,000 requests/s at peak, 2 s mean generation, 8 concurrent sequences per GPU replica, p99
    queueing ≤ 1 s. Size the fleet with Little's law and `max_load_for_slo`, and write a one-page
    design doc with the templates in [`../principal/`](../principal/).
    Success criteria:
    - Little's law gives ~2,000 sequences in flight (1,000/s × 2 s), i.e. 250 replicas' worth
      of slots before headroom. `max_load_for_slo(8, 2.0, 1.0)` gives **2.07 requests/s per
      replica** (52% busy) if each replica queues its own requests, i.e. **485 replicas**; one
      shared queue across the fleet (an M/M/c with c = 8R) needs only **252** (99% busy). Your
      answer reproduces both numbers and says which dispatch your router really implements.
    - Names the trade-off between batch size (throughput per GPU) and per-token latency.
    - States \$/month with the arithmetic (replicas × GPU \$/hour × 730 h) and one lever that cuts it.
    - Covers a zone or region loss: how many replicas survive and whether the 1 s queueing SLO
      still holds.
    - Scores ≥ 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
11. **Design: an availability budget.** A checkout flow calls 12 services. Model it with
    `availability()` and `brute_force()`, find the shared dependencies, and choose which calls to
    make soft (cached, async, degradable) to reach 99.95%.
    Success criteria:
    - The all-hard baseline is computed and matches `brute_force()` exactly (12 independent
      services at 99.95% each give 0.9995^12 = **99.40%**, ~52 h/year down, before any sharing).
    - At least one shared dependency is modelled once (not as independent copies) and its effect
      quantified.
    - The final design reaches ≥ 99.95% in the model, and each soft call names its degraded
      behaviour (what the user sees).
    - States the blast radius of the worst remaining hard dependency and the rollback plan for
      the change that makes a call soft.

## 18. Resources

- Jeffrey Dean and Luiz André Barroso, "The Tail at Scale", Communications of the ACM, 2013.
- John D. C. Little, "A Proof for the Queuing Formula: L = λW", Operations Research, 1961.
- J. F. C. Kingman, "The single server queue in heavy traffic", Mathematical Proceedings of the
  Cambridge Philosophical Society, 1961.
- Mor Harchol-Balter, *Performance Modeling and Design of Computer Systems: Queueing Theory in
  Action*, Cambridge University Press, 2013.
- Beyer, Jones, Petoff and Murphy (eds.), *Site Reliability Engineering*, O'Reilly, 2016
  ([sre.google/books](https://sre.google/books/)).
- Neil J. Gunther, *Guerrilla Capacity Planning*, Springer, 2007 (the Universal Scalability Law).
- Brendan Gregg, *Systems Performance*, 2nd ed., Addison-Wesley, 2020.
- Jeff Dean, "Designs, Lessons and Advice from Building Large Distributed Systems", LADIS
  keynote, 2009.
- Bianca Schroeder and Garth Gibson, "Disk failures in the real world: What does an MTTF of
  1,000,000 hours mean to you?", USENIX FAST, 2007.
- Daniel Ford et al., "Availability in Globally Distributed Storage Systems", USENIX OSDI, 2010.
- Asaf Cidon et al., "Copysets: Reducing the Frequency of Data Loss in Cloud Storage", USENIX ATC,
  2013.
- Ben Maurer, "Fail at Scale", ACM Queue, 2015.
- Gil Tene, "How NOT to Measure Latency" (talk), 2015.
- AWS postmortems: [Kinesis event, November 2020](https://aws.amazon.com/message/11201/) and
  [us-east-1 service event, December 2021](https://aws.amazon.com/message/12721/).

