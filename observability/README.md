# Observability: see inside a running system, and know when to wake someone up

A system you cannot see into is a system you cannot operate. This folder builds modern observability
from scratch: metric types with counter-reset handling and the Prometheus exposition format; four
ways to compute a percentile (exact, fixed buckets, HDR histogram, DDSketch with its relative-error
guarantee and exact merge); Facebook's Gorilla time-series compression at the bit level; a logging
pipeline with PII scrubbing and the full-text vs label-only indexing trade-off, with a small LZ77 +
Huffman compressor for the log chunks; distributed tracing with W3C `traceparent` propagation,
critical-path analysis and head vs tail sampling; wide events with dynamic sampling; SLO error
budgets with the Google SRE workbook's multiwindow, multi-burn-rate alerts evaluated on simulated
months of traffic; and the statistics of A/B tests (hash assignment, sample-ratio mismatch, the cost
of peeking, CUPED, the delta method for ratio metrics, false-discovery-rate control). No Prometheus,
no OpenTelemetry SDK: you see every line, and `observability_check.cpp` proves every claim.

> **Prerequisite:** [`../estimation/`](../estimation/) (percentiles, tail latency, Little's law),
> [`../reliability/`](../reliability/) (the failures your alerts will report). Helpful:
> [`../storage_engines/`](../storage_engines/) (section 7 is a storage engine for time series),
> [`../probabilistic/`](../probabilistic/) (section 5's sketches are cousins of HyperLogLog).
>
> **Used by:** [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md)
> (this module is its engine room), [`../interviews/30-experimentation-platform.md`](../interviews/30-experimentation-platform.md)
> (section 16 is its statistics), [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md),
> and section 10 ("Observability and SLOs") of every interview design.

<!-- maths -->
> **Maths for this module:** [Percentiles](https://github.com/aman1117/math/blob/main/statistics/README.md#percentiles) (p99) · [Histograms](https://github.com/aman1117/math/blob/main/statistics/README.md#histograms) (buckets) · [Quantile sketches](https://github.com/aman1117/math/blob/main/sketches/README.md#quantile-sketches) (percentiles from many machines) · [Error budgets and burn rates](https://github.com/aman1117/math/blob/main/reliability/README.md#error-budgets-and-burn-rates) (SLO alerts) · [Bayes' rule with counts](https://github.com/aman1117/math/blob/main/probability/README.md#bayes-rule-with-counts) (is this alert real?) · [Errors, power and sample size](https://github.com/aman1117/math/blob/main/inference/README.md#errors-power-and-sample-size) (how long an A/B test runs) · [Peeking](https://github.com/aman1117/math/blob/main/inference/README.md#peeking) (looking too early) · [Less noise: pairs, strata and control variates](https://github.com/aman1117/math/blob/main/inference/README.md#less-noise-pairs-strata-and-control-variates) (CUPED). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#observability).
<!-- /maths -->

## Files

Each topic is a header with all the logic, for example `metrics.hpp`, and a small program that shows
it at work: `metrics.cpp`, which you start with `./run observability/metrics`.

| File | What it teaches |
|------|-----------------|
| `metrics.hpp`, `metrics.cpp` | `Counter`, `Gauge`, `Histogram`, a `Registry` rendering the **Prometheus text format**; `increase()` with **counter-reset detection** vs naive `last - first`; a scraper with restarts; `series_count()` and `cardinality_ladder()`. |
| `sketches.hpp`, `sketches.cpp` | `exact_quantile()` (the reference), `FixedBucketHistogram` (`le` buckets + `histogram_quantile()`), `HDRHistogram` (answers within 0.4% of the truth), `DDSketch` (within 1%, exact merge, collapsing), `average_of_quantiles()` (the classic mistake), a fleet with a degraded host. |
| `gorilla.hpp`, `gorilla.cpp` | `BitWriter`/`BitReader`; **delta-of-delta** timestamps and **XOR** floats (`encode`/`decode`, bit-exact incl. NaN payloads and `-0.0`); `realistic_series()` and per-code-path statistics. |
| `tracing.hpp`, `tracing.cpp` | `format_traceparent`/`parse_traceparent` (W3C rules); call graphs instantiated into requests; `execute()` where **only the header crosses the network**; `critical_path()` from timestamps vs `longest_path_bruteforce()`; `head_sample`, `tail_sample`, `independent_sample` (the broken one). |
| `slo.hpp`, `slo.cpp` | Error budgets, `burn_rate_for()`, `detection_time_formula()`; 30-day minute-level timelines with diurnal traffic, deploy blips and incidents; `AlertRule` + `evaluate()` (prefix-sum windows); `score()`/`compare_strategies()`: precision, recall, detection and reset time. |
| `events.hpp`, `events.cpp` | Wide events with high-cardinality fields; uniform vs **dynamic sampling** with `sample_rate` weights; `find_needle()` (which field value is over-represented among errors). |
| `logs.hpp`, `logs.cpp` | A logging pipeline in miniature: `scrub()` (PII redaction with Luhn validation) vs `naive_scrub()`; `FullTextIndex` (inverted index, varint postings) vs `LabelIndex` (Loki-style streams of compressed chunks); `grep()` reference; `monthly_storage_cost()`. |
| `compress.hpp` | The chunk compressor of `logs.hpp`, lossless: **LZ77** (a repeat becomes "copy n bytes from d bytes back") plus **Huffman coding** (short codes for frequent symbols), the two ideas inside gzip. |
| `experiments.hpp`, `experiments.cpp` | A/B-test statistics: `assign()` (SHA-256 bucketing), `chi2_sf()`, `srm_test()`, `srm_scenario()`; `crossing_probability()` (peeking, by grid recursion), `group_sequential_constant()` (Pocock, O'Brien-Fleming), `peeking_simulation()`; `cuped_estimate()`, `required_sample_size()`, `power_simulation()`; `delta_method_ratio()` and `ratio_aa_experiments()` (per-page-view metrics); `benjamini_hochberg()` and `multiple_metrics_simulation()`. |
| `observability_check.cpp` | 52 checks in ~2 s: sketches vs exact quantiles, Gorilla round trips, counter resets, traceparent rules, critical path vs brute force, sampling, the SRE workbook table, scrubbing and index queries vs grep, the compressor's round trip, SRM, peeking vs recursion vs simulation, Pocock constants, CUPED vs $1-\rho^2$, delta method vs simulation, Benjamini-Hochberg, plus negative controls. |
| `trace_visual.cpp` | One checkout request step by step: spans opening and closing with the `traceparent` each received, a Gantt chart with the critical path, and a "what if this call were 2x faster" replay. |
| `make_figures.cpp` → `images/` | The 11 figures below, from the module's own code. |

### Suggested order

1. Read sections 1–3, then run `./run observability/metrics`: the exposition format and the
   counter-reset numbers.
2. Read sections 4–5 and run `./run observability/sketches`.
3. Read sections 6–7 and run `./run observability/gorilla` with the code table of section 7 next to
   `encode()`.
4. Read section 8, run `./run observability/events` and `./run observability/logs`: scrubbing, the
   two indexes and their bills.
5. Run `./run observability/trace_visual` (Enter between steps; `--no-pause` prints everything at
   once), read sections 9–10, run `./run observability/tracing` (20,000 traces).
6. Read sections 11–12 with `./run observability/slo` open.
7. Read sections 13–15, then section 16 with `./run observability/experiments` open.
8. Run `./run observability/observability_check`: everything, checked in ~2 s.
9. Read sections 17–19, then answer the interview questions out loud and do the exercises.

Redraw the pictures with `./run observability/make_figures`. Run everything from the repo root. The
first run of a program also compiles it; after that each one takes about 2 seconds or less. All
random numbers are seeded, so you will see the numbers quoted here.

---

## 1. Monitoring vs observability, and the signals

**The problem.** At 03:12 the checkout error rate goes from 0.02% to 2%. You must answer, in
order: *is it real?*, *how bad?*, *where?* (service, region, build, customer) and *why?*. The first
two are **monitoring**: predefined questions over aggregates, answered by dashboards and alerts
(known unknowns). The last two need **observability**: asking *new* questions of the telemetry the
system already emits, without shipping code (unknown unknowns). You need both.

| Signal | What it is | Cost grows with | Great for | Bad at |
|---|---|---|---|---|
| **Metrics** | numbers aggregated in-process, sampled every 10–60 s | number of series (**cardinality**), not traffic | alerts, SLOs, trends | per-user, per-request questions |
| **Logs** | one record per event | traffic x bytes | details of one event, audit | aggregation and cross-service correlation |
| **Traces** | a tree of spans per request | traffic x spans (so: sampled) | latency attribution, dependencies | aggregate statistics |
| **Wide events** | one structured event per unit of work, many fields | traffic x width (so: sampled) | slicing by any field after the fact | nothing fundamental; needs a columnar store |
| **Profiles** | sampled stack traces over time | hosts x rate (small) | which function burns CPU | request-level causality |

"Three pillars" (metrics, logs, traces) is the classic framing; the newer one argues that wide
events are the source of truth and the rest are views of them. In an interview, what matters is
saying *which signal answers which question at what cost*.

```mermaid
flowchart LR
    Code["Service code"] --> SDK["Instrumentation SDK<br/>counters, histograms,<br/>spans, events"]
    SDK -->|"pull: GET /metrics every 15 s"| Scraper["Metrics scraper"]
    SDK -->|"push: OTLP spans and events"| Collector["Collector<br/>batching, tail sampling,<br/>redaction"]
    Scraper --> TSDB["Time-series DB<br/>Gorilla-style chunks"]
    Collector --> TraceStore["Trace store"]
    Collector --> EventStore["Columnar event store"]
    TSDB --> Rules["Alerting rules"]
    Rules --> Pager["Alert manager<br/>dedup, routing, silences"]
    Pager --> OnCall["On-call engineer"]
    TSDB --> Dash["Dashboards"]
    TraceStore --> Dash
    EventStore --> Dash
    Dash --> OnCall
```

**Pull vs push.** Prometheus *pulls* (scrapes `GET /metrics`): the monitoring system controls the
load and knows when a target is down (`up == 0`). *Push* (StatsD, OTLP) suits short-lived jobs, NAT
and event data, but the backend must absorb floods. **Where to aggregate** decides the bill:
in-process aggregation costs O(series), which means it grows in proportion to the number of series
however busy the service is; shipping raw events costs O(traffic) (section 15).

## 2. What to measure: golden signals, RED and USE

| Method | For | Signals | Origin |
|---|---|---|---|
| **Four golden signals** | user-facing systems | latency (successes and failures separately), traffic, errors (incl. 200s with wrong content), saturation | Google SRE book (2016) |
| **RED** | every request-driven service | **R**ate, **E**rrors, **D**uration (a histogram) | Tom Wilkie (~2015) |
| **USE** | every resource (CPU, disk, pools) | **U**tilization, **S**aturation (queued work), **E**rrors | Brendan Gregg (~2012) |

RED says *users* are hurting; USE says *which resource* is the bottleneck. Three subtleties:
**separate the latency of errors** (a 2 ms 503 *improves* average latency during an outage);
**saturation predicts, utilization lags** (a growing queue is the earliest warning: by Little's law
from [`../estimation/`](../estimation/), items in the queue = arrival rate x time each one waits, so
at the same arrival rate a queue twice as long means waits twice as long); and **measure at the
edge** (server metrics miss requests that died at DNS, TLS or the load balancer). Page on
**symptoms** users feel (SLO burn), use **causes** (CPU, replica lag) for dashboards and tickets
(section 13).

## 3. Metric types and the math they allow

**The problem.** A dashboard says the service handled 252,232 requests in two hours; it handled
721,112. The counter reset on three restarts and the query subtracted the first sample from the last.

| Type | Semantics | Legal | Illegal |
|---|---|---|---|
| **Counter** | monotonic total, resets to 0 on restart | `rate()`, `increase()`; sum across instances *after* rate | graphing raw values; `last - first` |
| **Gauge** | current value (queue depth, memory) | avg/min/max over time and instances | `rate()` |
| **Histogram** | a counter per `le` bucket + `_sum` + `_count` | add across instances, subtract across time, *then* estimate quantiles | averaging quantiles |
| **Summary** | quantiles computed in-process | read one instance's p99; `_sum` and `_count` add across instances | **aggregating the quantiles** (averaging or summing p99s across instances or time) |

`Registry::render()` writes what `GET /metrics` returns (buckets are **cumulative**, so `+Inf`
equals `_count`; the check verifies it on the rendered text):

```
http_requests_total{code="200",method="GET"} 194
http_requests_total{code="500",method="GET"} 6
http_request_duration_seconds_bucket{method="GET",le="0.05"} 93
http_request_duration_seconds_bucket{method="GET",le="0.1"} 147
http_request_duration_seconds_bucket{method="GET",le="+Inf"} 200
http_request_duration_seconds_sum{method="GET"} 16.7788
http_request_duration_seconds_count{method="GET"} 200
```

**Counter resets.** Any drop between samples means a restart, so the new value *is* the increase
since then (`increase()` in `metrics.hpp`):

```cpp
for (std::size_t i = 1; i < samples.size(); ++i) {
    const double prev = samples[i - 1].value, cur = samples[i].value;
    total += cur >= prev ? cur - prev : cur;
}
```

On a process at ~100 req/s scraped every 15 s for 2 hours with three restarts: true 721,112;
`increase()` 718,395 (−0.377%, the requests served between the last scrape and each crash die with
the process); naive `last - first` 252,232 (−65.0%). PromQL's `rate()` does the same plus an
extrapolation to the window edges: if the samples cover only 45 s of a 60 s window, it scales the
increase by 60/45. Two rules follow: `rate()` **before** `sum()` (summing raw counters hides one
instance's reset in another's growth), and make the `rate()` window cover several scrapes (about 4x
the interval is a common rule of thumb).

## 4. Percentiles, and why you cannot average them

**The problem.** The p99 of a service is the time that 99% of its requests stay under. Ten hosts
report their p99s; a dashboard averages them and shows 487 ms. Users experience 615 ms. Nobody
notices, because the number looks plausible.

Percentiles matter because the tail is what users remember. Take a page that calls 100 backends,
each of them slow in 1% of its calls, independently of the others. All 100 calls are fast with
chance $0.99^{100} = 0.37$, so 63% of the pages wait for at least one slow call ("The Tail at Scale"
in [`../estimation/`](../estimation/)). But a percentile is an **order statistic**: the value at a
fixed position after sorting one specific set. Order statistics do not compose. With $A \cup B$ for
the requests of hosts A and B together, in general:

```math
\text{p99}(A \cup B) \ne \frac{\text{p99}(A) + \text{p99}(B)}{2},
\qquad
\text{p99}(\text{day}) \ne \text{mean of the 1{,}440 per-minute p99s}
```

"In general", because two identical hosts do give equality. All that the two numbers tell you is
that the p99 of the union lies somewhere between them.

![Averaging per-host p99s](images/averaged_percentiles.svg)

**What to look at:** left, `fleet_latencies()`: nine healthy hosts (2,000 requests, p99 ~300 ms) and
a degraded h0 (600 requests, p99 ~2 s). Mean of the ten p99s **487 ms**; true p99 of all 18,600
requests **615 ms**; ten merged DDSketches (section 5) **613 ms**. Right, as h0's traffic share
changes, the averaged number is *too high* when h0 serves little (376 vs 333 ms at 2%: it weighs 10%
in the mean but holds few requests) and *too low* when it serves a lot (485 vs 1,223 ms at 2x). Not
even a bias you could correct.

What composes: counts, sums, histogram buckets and **mergeable** sketches. Ship those from every
host, merge, and compute the quantile once (the negative control in the check: the mean of p99s is
21% off, the merged sketch within 1%). The same holds over time: sum bucket increases over the
hour, do not average per-minute p99s. And beware **coordinated omission**: a closed-loop load
generator stops sending exactly when the server stalls, hiding the stall (Gil Tene, "How NOT to
Measure Latency").

## 5. Histograms and quantile sketches

**The problem.** You want p50/p99/p99.9 per endpoint and region every 10 s across 5,000 hosts,
mergeable over any range, in a few KB per series. Keeping every latency is out (10k req/s is 864
million values a day per host). You need a small, cheap, **mergeable** summary, accurate in the tail.

**Fixed buckets (Prometheus).** Count into buckets with fixed bounds (the Go client's `DefBuckets`:
`.005, .01, .025, .05, .1, .25, .5, 1, 2.5, 5, 10` s; the Python client adds `.075`, `.75` and
`7.5`). `histogram_quantile()` finds the bucket holding rank $q \cdot n$ (for the p99 of 1,000
values, the 990th) and assumes that the values are spread evenly inside it. Example: 95% of the
requests are under 250 ms and 99.5% under 500 ms. Then p99 lies 4 of the 4.5 points into the 250–500
ms bucket, at $250 + 250 \times 4 / 4.5 = 472$ ms. In code (`FixedBucketHistogram::quantile`):
`lower + (upper - lower) * (rank - below) / in_bucket`. The error is bounded by **your bucket
width**, not by a percentage. On 100,000 lognormal latencies (median 50 ms):

| quantile | exact | Prometheus default (12 buckets) | HDR, $p = 7$ | DDSketch, $\alpha$ = 1% |
|---|---|---|---|---|
| p50 | 50.14 ms | 50.27 (0.3%) | 50.05 (0.19%) | 50.28 (0.27%) |
| p90 | 139.61 ms | 182.12 (**30.4%**) | 139.78 (0.12%) | 139.44 (0.12%) |
| p99 | 320.02 ms | 398.89 (**24.6%**) | 320.51 (0.15%) | 323.00 (0.93%) |
| p99.9 | 576.15 ms | 759.26 (**31.8%**) | 575.49 (0.11%) | 576.91 (0.13%) |
| buckets | | 12 | 1,031 used (3,287 allocated) | 307 |

The p99 sits in the 250–500 ms bucket and interpolation cannot know most of those requests are near
250 ms. The practical fix: **put a bucket boundary at your SLO threshold**; then "fraction under 300
ms" is an exact ratio of two counters, which is all an SLO needs (section 11).

**HDR histogram** (Gil Tene). A power-of-two magnitude plus $2^p$ linear sub-buckets:
`HDRHistogram::index` keeps the top $p+1$ bits of the value, so each bucket's width over its lower
edge is at most $2^{-p}$ and the midpoint is within $2^{-(p+1)}$ (0.39% at $p = 7$; the check
measures at most 0.754 of the bound). Fast integer-only recording, but it preallocates the whole
range (3,287 buckets for 1 us to 1 h).

**DDSketch** (Masson, Rim, Lee, VLDB 2019) is the cleanest log-bucket design. The bucket edges are
the powers of a number $\gamma$ a little above 1, so each bucket is wider than the one before by the
same factor. You choose $\alpha$, the relative error you accept, and that fixes $\gamma$. Example
with $\alpha = 0.01$ (1%): $\gamma = 1.01 / 0.99 = 1.0202$. A latency of 50 ms has
$\log_\gamma 50 = \ln 50 / \ln \gamma = 195.6$, rounded up: bucket 196. That bucket covers 49.41 to
50.41 ms, and the sketch answers 49.90 ms, off by 0.2%. In general ($\lceil \cdot \rceil$ rounds
up):

```math
\gamma = \frac{1+\alpha}{1-\alpha}, \qquad
k = \lceil \log_\gamma x \rceil, \qquad
\text{bucket } k \text{ covers } (\gamma^{k-1}, \gamma^{k}], \qquad
\hat{x}_k = \frac{2\gamma^{k}}{\gamma + 1}
```

Why does the sketch answer $\hat{x}_k$? Because it is the one value whose relative errors at the two
edges of the bucket are equal; any other value is worse at one edge. These errors are
$\frac{\hat{x}_k - \gamma^{k-1}}{\gamma^{k-1}} = \frac{2\gamma}{\gamma+1} - 1$ and
$\frac{\gamma^{k} - \hat{x}_k}{\gamma^{k}} = 1 - \frac{2}{\gamma+1}$, both equal to
$\frac{\gamma-1}{\gamma+1}$. Now put in $\gamma - 1 = \frac{2\alpha}{1-\alpha}$ and
$\gamma + 1 = \frac{2}{1-\alpha}$: the ratio is exactly $\alpha$. The true quantile lies in the
bucket where the cumulative count crosses the rank, so the answer is within $\alpha$ **for every
quantile and every distribution**: the check measures a worst case of exactly 1.000 x $\alpha$ over
165 quantiles (the bound is tight). (The rank here is $\lfloor q(n-1) \rfloor$, rounded down and
counted from 0. It differs from Prometheus' $q \cdot n$ by at most one position.)

**Size**: $\log_\gamma(x_{\max}/x_{\min})$ buckets. For small $\alpha$, $\ln\gamma \approx 2\alpha$,
which is 0.02 at 1%, so 1 us to 1 hour needs $\ln(3.6 \times 10^9) / 0.02$, that is **1,101**
buckets (real data touched 307), a few KB. **Merge** = add counts per bucket: identical to the
sketch of the union (checked on 20 random merges in random order). **Bounded memory**:
`maybe_collapse()` merges the *lowest* buckets past a cap; capped from 276 to 120 buckets, p75–p99.9
stay within 1% while p1 becomes 803% off, the right trade for latency.

![Sketch error vs memory](images/sketch_error_vs_memory.svg)

**What to look at:** worst relative error over p50–p99.9 vs buckets. The red star is the Prometheus
default: 26–31% error. *Linear* buckets (orange) are hopeless on the heavy Pareto tail. Exponential
buckets, HDR and DDSketch fall on roughly one line, ~1% at 100–250 buckets, because they are all
**log-spaced**. That is the honest conclusion: the magic is log spacing; what DDSketch adds is a
guarantee without knowing the range in advance, sparse storage and exact merges with a memory cap.
Prometheus native histograms and OpenTelemetry's exponential histogram use the same idea. The
latter's base is $2^{2^{-\text{scale}}}$: at scale 3 that is $2^{1/8} = 1.09$, buckets 9% apart.

| Option | Pros | Cons | Use when |
|---|---|---|---|
| Summary (client quantiles) | cheap to read | **quantiles not aggregatable** | one process, never aggregated |
| Fixed buckets | exact merge and exact threshold fractions | error = bucket width | SLO thresholds known |
| HDR histogram | fast, relative error $2^{-(p+1)}$, mergeable | preallocates its range | in-process recording, load testers |
| DDSketch | relative error $\le \alpha$ everywhere, exact merge, collapsible | a log per insert | fleet-wide percentiles |
| t-digest | very accurate at the extremes, compact | no hard relative bound, approximate merge | analytics engines |
| KLL / GK | provable rank error $\epsilon n$ (with $\epsilon$ = 1%: ask for the 9,900th of 10,000 values, get one between the 9,800th and the 10,000th) | rank error is the wrong metric for long tails | approximate SQL percentiles |

**When not to use a sketch:** if the only question is "what fraction met 300 ms", two counters are
exact and cheaper.

## 6. Cardinality: the bill nobody sees coming

**The problem.** An engineer adds `user_id` as a label "to debug one customer". Two hours later
the metrics backend runs out of memory and alerting goes dark for the whole company.

Every distinct combination of label values is a separate **time series** with its own in-memory
chunk, index postings and storage, and the count is a **product**: the series per label set, times
the number of values of every label. One latency histogram has 14 series per label set (11 buckets +
`+Inf` + `_sum` + `_count`). With 50 services, 20 instances, 30 endpoints and 8 status codes it
costs

```math
14 \times 50 \times 20 \times 30 \times 8 = 3{,}360{,}000 \text{ series}
```

![Cardinality explosion](images/cardinality.svg)

**What to look at:** that histogram as labels are added one at a time (`cardinality_ladder()`).
Service, instance, endpoint and status already give 3,360,000 series; region (6 values) and customer
tier (4) make it 80,640,000; a 1,000-value `user_id` multiplies that to 80.6 **billion**. Memory
assumes ~4 KiB per active series (an order-of-magnitude assumption for an in-memory head with index;
systems differ). The product is an upper bound (only combinations that occur create series), but
high-cardinality labels do co-occur with everything.

Controls: never put unbounded values in labels (ids, raw URLs, error messages; normalize to route
templates and enums); per-team series budgets enforced at ingestion (Prometheus' per-scrape
`sample_limit`, vendor quotas); drop `instance` after aggregating with recording rules; move "which
customer" questions to events and traces (section 8). Hosted metrics are commonly billed per active
series: at an **assumed** \$0.05 per series-month, 3.36 million series cost \$168,000 a month, and
dropping `instance` (20x fewer) saves \$160,000.

## 7. Storing time series: Gorilla compression

**The problem.** 10 million series sampled every 10 s at 16 bytes per (timestamp, float64) is
$10^7 \times 8{,}640 \times 16 = 1.4 \times 10^{12}$ bytes, 1.4 TB a day (one sample every 10 s
makes 86,400 / 10 = 8,640 a day), mostly queried in the last hours by dashboards and alerts that
need millisecond answers. You want recent data in RAM. Facebook's Gorilla (VLDB 2015) made that
possible by compressing points to ~1.37 bytes on average.

**Timestamps: delta-of-delta.** With a fixed scrape interval the *change* of the interval,
$D = (t_n - t_{n-1}) - (t_{n-1} - t_{n-2})$, is almost always 0 (`write_dod()`). The more unusual
$D$ is, the longer its code:

| $D$ (s) | 0 | $[-63, 64]$ | $[-255, 256]$ | $[-2047, 2048]$ | else |
|---|---|---|---|---|---|
| bits | `0` | `10` + 7 | `110` + 9 | `1110` + 12 | `1111` + 32 |

(Why −63 to 64? 7 bits have 128 patterns, one for each of these numbers. The other limits follow in
the same way.)

**Values: XOR with the previous value.** A float64 is scientific notation in base 2: 1 sign bit, 11
bits for the exponent and 52 for the digits (the mantissa). Values that are close share the sign,
the exponent and the first digits, so their XOR (a 1 wherever two bits differ) is zero or a short
run of meaningful bits with zeros on both sides (`encode()`, shortened):

```cpp
if (x == 0) {
    w.write(0b0, 1);  // same value: 1 bit
} else if (prev_lead >= 0 && lead >= prev_lead && trail >= prev_trail) {
    w.write(0b10, 2);  // fits the previous window
    w.write(x >> prev_trail, 64 - prev_lead - prev_trail);
} else {
    const int length = 64 - lead - trail;
    w.write(0b11, 2);  // new window
    w.write(lead, 5);
    w.write(length & 63, 6);  // 64 meaningful bits is stored as 0
    w.write(x >> trail, length);
}
```

(Our block header stores the point count instead of the paper's end marker.) The check round-trips
8,336 random points bit for bit, including NaN payloads, `-0.0`, infinities and subnormals, through
all eight code paths.

| Series (720 points, 60 s, 3% jitter) | bits/point | ratio | value codes same / reuse / new |
|---|---|---|---|
| constant (`up`, limits) | 3.11 | 41x | 719 / 0 / 0 |
| counter (`requests_total`) | 23.21 | 5.5x | 0 / 604 / 115 |
| integer gauge (connections) | 5.66 | 22.6x | 428 / 283 / 8 |
| gauge, one decimal (CPU %) | 56.44 | 2.3x | 12 / 702 / 5 |
| random float64 (worst case) | 60.10 | 2.1x | 0 / 715 / 4 |

![Gorilla bits per point](images/gorilla_bits.svg)

**What to look at:** timestamps (grey) cost 1.89 bits per point even with 3% of scrapes a second
late (640 of the 718 deltas-of-deltas were 0; one late scrape disturbs three in a row: +1, −2, +1).
Values decide everything: repeats cost 1 bit (green, right), so constants and integer gauges
compress 41x and 23x, counters 5.5x. A gauge with **one decimal** is nearly as bad as noise (56 vs
60 bits): just as 1/3 = 0.333... never ends in decimal, 0.1 never ends in binary, so 40.3 and 40.4
differ in 23 of the 52 mantissa bits, spread over 45 places. The paper's 1.37 bytes (11 bits,
dashed) reflects Facebook's integer-heavy production mix. Practical rule: **emit integers** (bytes,
milliseconds) and round gauges to whole units.

**The rest of a TSDB.** Prometheus' TSDB (like Gorilla and M3DB) adds a write-ahead log, an
in-memory head of ~2 hours of chunks, immutable 2-hour blocks compacted into larger ones (an
LSM-tree shape, [`../storage_engines/`](../storage_engines/)), an inverted index from label pairs to
series ids, retention by dropping whole blocks, and downsampled rollups for long ranges.

```mermaid
flowchart TD
    Scrape["Scraped samples"] --> WAL["Write-ahead log"]
    Scrape --> Head["Head block in RAM<br/>one compressed chunk per series"]
    Head -->|"every 2 h"| Block["Immutable 2 h block<br/>chunks + index"]
    Block -->|"compaction"| Big["Larger blocks"]
    Big -->|"retention"| Drop["Delete old blocks"]
    Big -->|"downsampling"| Roll["5 min and 1 h rollups"]
    Query["PromQL query"] --> Index["Inverted index<br/>label pair to series ids"]
    Index --> Head
    Index --> Big
```

**Scaling past one node.** One Prometheus server holds a few million active series; beyond that
the standard moves are: (1) **functional and hash sharding** of scrape targets across servers
(each owns a subset of series), (2) **HA pairs** that scrape the same targets independently,
deduplicated at query time (cheaper than replicating writes, and monitoring tolerates the small
gaps), (3) **remote write** of samples to a horizontally scaled store (Thanos, Cortex/Mimir, M3)
that shards series by hash of the label set, replicates them (typically 3x, quorum writes),
keeps long-term blocks in object storage and runs a query tier that fans out and merges
([`../partitioning/`](../partitioning/), [`../blob_storage/`](../blob_storage/)), and (4)
**hierarchical aggregation** (recording rules or a streaming aggregator that drops `instance`
before the global tier), the design of Google's Monarch: regional zones keep the raw data near
its sources, global queries push down to them. Alerting rules should evaluate as close to the
data as possible (per region) so a global-tier outage does not silence every page. The full
design lives in [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md).

**When not to use it:** irregular, per-request data has no fixed interval; store it as events in a
columnar store (section 8).

## 8. Logs and wide structured events

**The problem.** Errors are up 0.3 points. Metrics say which endpoint, not *which customer*
(cardinality, section 6). Logs could, but you sample them 1-in-20 to afford them, and the broken
customer's 21 errors became zero. That is not even bad luck: each error is dropped with chance
19/20, all 21 with chance $(19/20)^{21} = 0.34$.

**Structured, not printf.** Emit one event per unit of work per service with **every** piece of
context, typed, with consistent field names and the `trace_id`:

```json
{"ts": 1700000123.05, "service": "checkout", "endpoint": "/api/v1/cart", "status": 503,
 "duration_ms": 41.7, "customer_id": "cust_4242", "build_id": "build_7f3a", "region": "us-east",
 "flag_new_cart": false, "trace_id": "db5b5fab8f4d3e27...", "retry_count": 1, "sample_rate": 1}
```

High-cardinality fields are welcome; a **columnar** store makes `GROUP BY customer_id WHERE status
>= 500` read two columns (the lineage of Facebook's Scuba, Honeycomb and ClickHouse-style stores).

**Dynamic sampling.** Uniform 1-in-N throws away rare events with the common ones. Instead pick a
rate per key: rare keys and errors at 1, busy keys at $\text{count}/\text{target}$. Each kept event
$i$ records its `sample_rate` $r_i$, and the number of real events is estimated by their sum (the
hat marks an estimate):

```math
\widehat{\text{count}} = \sum_{\text{kept events } i} r_i
```

This is **unbiased**, which means right on average: an event is kept with probability $1/r$ and then
counts $r$ times, so on average it counts once. `events.cpp`: 60,000 events (~170 bytes as JSON),
one customer on one build failing 60% of the time (21 of its 97 requests) among 0.3% background
errors, 213 errors in total:

| Policy | Kept | Errors kept | Est. errors | Top suspect (`find_needle`) |
|---|---|---|---|---|
| uniform 1/20 | 3,036 (5.1%) | 7 / 213 | 140 | `region=us-west` (lift 2x): noise |
| dynamic, 200 per (endpoint, status) | 3,093 (5.2%) | **213 / 213** | 213 | `customer_id=cust_4242` (**lift 40x**) |

`find_needle()` is the idea behind Honeycomb's BubbleUp: for each field value, divide its share of
the errors by its share of the traffic. The result is the **lift**. From the true counts, the
needle's lift is (21/213) / (97/60,000) = 61x. The program prints 40x because it sees only the kept
events, and their weights put this customer's traffic at 151 requests instead of 97; nothing else
comes near either number. Uniform sampling kept none of the needle's errors; dynamic sampling, at
the same volume, makes it jump out. The price: busy keys get noisier, because an event kept with
chance 1/89 counts either 89 times or not at all (the check sees 1.6% error on the total, up to 9.2%
on a busy endpoint).

### The logging platform: agent, buffer, indexer, tiers

**The problem.** 2,000 services write 10 TB of logs a day. A deploy ships with DEBUG on and the
volume doubles within the hour; the indexers fall behind, so during the incident nobody can
search the last 20 minutes; a week later a security review finds card numbers in search results.

```mermaid
flowchart LR
    App["Service<br/>stdout or file"] --> Agent["Node agent<br/>parse, add metadata,<br/>scrub PII, rate-limit"]
    Agent -->|"compressed batches"| Buf["Buffer: Kafka topic<br/>hours of retention"]
    Buf --> Idx["Indexer or ingester<br/>index, cut chunks"]
    Buf --> Arch["Raw archive<br/>object storage"]
    Buf --> SIEM["Security analytics"]
    Idx --> Hot["Hot: SSD, days"]
    Hot -->|"age out"| Warm["Warm: cheaper nodes<br/>or searchable snapshots"]
    Warm -->|"age out"| Cold["Cold: object storage"]
    UI["Search UI"] --> Hot
    UI --> Warm
```

- **Agent** (Fluent Bit, Vector, the OpenTelemetry Collector, Filebeat): tails files or stdout,
  parses into fields, adds pod/node/build, **scrubs** secrets, rate-limits each source so one
  noisy pod cannot starve its neighbours, and spools to local disk when downstream is slow. It is
  the only place where a secret can be stopped *before* it leaves the host.
- **Buffer** ([`../messaging/`](../messaging/)): 10 TB/day is 116 MB/s on average; absorbing a
  6-hour indexer outage needs $116 \times 21{,}600 \approx 2.5$ TB, 7.5 TB of broker disk at
  replication 3. It also fans out: indexer, raw archive and security analytics read the same stream.
- **Indexer**: the two designs below.

**Scrubbing** (`scrub()` in `logs.hpp`). 50,000 synthetic lines with 106,620 planted secrets
(emails, client IPs, card numbers written three ways, bearer tokens) and 15,068 look-alikes:
16-digit order ids that fail the **Luhn checksum**, which every card number passes. (From the right,
double every second digit, subtract 9 if the result is above 9, and add up all digits: the total
must end in 0. One random number in ten passes.)

| Scrubber | Secrets leaked | Order ids kept |
|---|---|---|
| `naive_scrub`: email regex + `\b\d{16}\b` | 55,206 / 106,620 (IPs, spaced cards, tokens) | 0 / 15,068 (all destroyed) |
| `scrub`: tokens first, emails, card candidates **only if Luhn holds**, IPs truncated to /24 | **0** | **15,068** |

Regexes are the backstop. The fix that scales is structured logging with an allowlist of fields
that may be logged, typed so that `card`, `token` or `password` cannot be emitted at all. IP
addresses can count as personal data (under GDPR, for example), hence truncation.

**Full-text vs label-only indexes** (`./run observability/logs`, 50,000 lines, 10.4 MB):

| | Full-text (Lucene/Elasticsearch-style) | Label-only (Loki-style) |
|---|---|---|
| Index | every token → postings: **3.91 MB, 37% of raw**, 80,888 terms | 18 streams → 168 chunk refs: **6.1 KB** |
| Data | compressed source next to the index, on SSD | compressed chunks, 1.92 MB (5.4x), in object storage |
| Needle (one request id) | 3 bytes of postings, then fetch 1 line | `{svc="auth"}`: 29 chunks, 1.8 MB scanned; no label: all 168 chunks, 10.4 MB |
| "upstream timeout" (2,518 hits) | 5,042 B of postings + 2,518 line fetches | `{level="error"}`: 12 chunks, 0.5 MB scanned |
| Cost lands on | ingest CPU and SSD storage | query CPU (decompress and grep) |

Both answer every query exactly like `grep` (the check compares them). The chunks are compressed by
`compress.hpp`, a small version of what gzip does: LZ77 replaces a string that appeared before by
"copy n bytes from d bytes back", then Huffman coding gives frequent symbols short codes and rare
ones long codes. Its size is within 1% of gzip's on these lines. Our lines carry random ids (5.4x
compression; real logs usually do better) and real engines encode postings more cleverly: read the
ratios as orders of magnitude. The bill (`monthly_storage_cost`) for 10 TB/day kept 30 days (300 TB
raw). **Assumed unit prices**, the repo's canonical ones: SSD as network block storage at
\$0.08/GB-month ([`../principal/cost_model.hpp`](../principal/cost_model.hpp)), **two copies**
(primary + one replica) on disks kept **70% full**; object storage at \$0.023/GB-month (the
[`../interviews/README.md`](../interviews/README.md) cheat sheet), no extra copies; compute (ingest,
indexing, queries) is *not* in these lines, at \$35 per vCPU-month (\$140/month per 4 vCPU) where
you add it:

```math
\underbrace{300{,}000 \text{ GB} \times (\tfrac{1}{5.42} + 0.374) \times \tfrac{2}{0.7} \times \$0.08}_{\text{full-text on SSD}} \approx \$38{,}300,
\qquad
\underbrace{\tfrac{300{,}000}{5.42} \text{ GB} \times \$0.023}_{\text{label-only, object storage}} \approx \$1{,}270 \text{ per month}
```

About 30x apart, or \$3,830 vs \$127 a month per TB/day ingested. The toy index (0.56x raw per copy,
no positions or doc values) flatters full text: at an assumed 1.0x raw per copy for a full engine
the SSD line is \$68,600 (\$6,860 per TB/day, ~54x), before the indexing CPU full text also needs.
[`../interviews/35-logging-platform.md`](../interviews/35-logging-platform.md) prices its designs
with the same unit costs. The label-only design pays at query time. If six services shared the 10 TB
equally, a needle over one day of one of them would scan 1.7 TB: ~1,700 core-seconds at an assumed 1
GB/s of grep per core, fine during an incident, ruinous as a dashboard. Labels create streams, so
they obey the cardinality rules of section 6 (a `user_id` label makes millions of tiny chunks).

**Tiers, retention, sampling.** Hot SSD for days, warm nodes or searchable snapshots for weeks,
object storage for months, a raw compressed archive for compliance. Partition indexes by time so
retention drops whole partitions (as TSDB blocks do). Retention follows the log class: DEBUG for
days, application logs for weeks, security audit logs for a year or more as a separate,
tamper-evident stream ([`../security/`](../security/) sections 16–17). Keep every error, sample
INFO by key (dynamic sampling above), keep DEBUG off but switchable per service at runtime, and
give each team an ingest quota. **When not to build this:** at a few GB a day, a hosted log tool or
files plus `grep` win; the 20 numbers behind alerts and SLOs are cheaper and exact as metrics.

## 9. Distributed tracing

**The problem.** Checkout p99 went from 220 to 400 ms. It calls 9 services and every team's
dashboard looks fine. Which one is it?

A **trace** is the tree of work one request caused; each node is a **span** (trace id, span id,
parent id, service, operation, start, end, status, attributes). Google's Dapper (2010) set the
model; Zipkin (Twitter, 2012), Jaeger (Uber, 2017) and OpenTelemetry (2019, merging OpenTracing and
OpenCensus) implement it. Only the *context* crosses process boundaries, in the W3C Trace Context
header:

```
traceparent: 00-db5b5fab8f4d3e27dda1494c73cf256d-c7fde805ec99108d-01
             version, trace id (16 bytes), parent span id (8 bytes), flags (01 = sampled)
```

`parse_traceparent()` applies the spec's rules (lowercase hex, version `ff` invalid, all-zero ids
invalid); an invalid header starts a new trace, never fails the request. `tracestate` carries vendor
data and `baggage` application key-values.

```mermaid
sequenceDiagram
    participant U as User
    participant F as frontend
    participant A as auth
    participant C as catalog and cart
    participant R as recommendations
    participant P as pricing
    participant D as postgres
    U->>F: GET /checkout, no traceparent
    Note over F: new trace id, root span, sampled from the trace id
    F->>A: traceparent 00-trace-spanF-01
    A-->>F: 200 after 3.6 ms
    par stage 2 in parallel
        F->>R: traceparent 00-trace-spanF-01
        R-->>F: 200 after 42.9 ms
    and
        F->>C: traceparent 00-trace-spanF-01
        C-->>F: done after 12.2 ms, off the critical path
    end
    F->>P: traceparent 00-trace-spanF-01
    P->>D: traceparent 00-trace-spanP-01
    D-->>P: rows after 5.1 ms
    P-->>F: quote after 12.3 ms
    F-->>U: 200 after 61.5 ms
```

In `trace_visual.cpp` every downstream header carries the *caller's* span id as its third field, so
a collector rebuilds the tree from spans arriving in any order (the check: on 3,000 checkouts, one
root, one trace id, every parent present). Our spans are timed by the caller, send → response
(OpenTelemetry's `CLIENT` kind), so they include both network legs; a `SERVER` span times only the
callee. Real systems record both: the gap is network plus queueing. They also come from different
clocks: a callee's span can appear to start before its caller sent the request (milliseconds of skew
are normal), so trace UIs and critical-path tools shift child spans to fit inside the caller's
client span rather than trusting raw cross-host timestamps.

**The critical path** is the chain of work that determined end-to-end latency; speeding up anything
off it changes nothing. The smallest example: a service calls A (10 ms) and B (30 ms) in parallel
and waits for both, so it waits max(10, 30) = 30 ms. Halving A changes nothing; halving B saves 15
ms. The service waited for the call that finished **last**. So walk back from the end of the
request: follow the child that finished last, then the one that finished last before that child
started, and so on. `critical_path()` does this with timestamps alone:

```cpp
const std::function<void(const Span&)> walk = [&](const Span& span) {
    double cursor = span.end;
    for (const Span* child : children[span.span_id]) {  // the last one to finish first
        if (child->end > cursor) continue;  // overlaps a child already on the path: parallel
        segments.push_back({&span, child->end, cursor});
        walk(*child);
        cursor = child->start;
    }
    segments.push_back({&span, span.start, cursor});
};
```

The reference `longest_path_bruteforce` ignores timestamps and enumerates every path through the
request plan; on 150 random call trees (1–36 spans) lengths agree to 1e-9 and the spans match. With
server-only spans (`client_spans = false`) the return leg is invisible and 1 of the 150 trees
follows the wrong branch (exercise 3).

![Critical path](images/critical_path.svg)

**What to look at:** left, the 61.5 ms checkout of `trace_visual.cpp`: catalog (12 ms) and cart (9
ms) finish 30 ms before recommendations, so they are irrelevant; the red segments sum to exactly
61.46 ms, recommendations alone 70%. The visual's replay: halving recommendations' work cuts latency
34% (61.5 → 40.4 ms; it owns 70% of the time, and half of that is 35%: Amdahl's law), halving
catalog's 0%. Right, over 4,000 traces: recommendations owns 59% of critical-path time, postgres
18%, pricing 10%, cart and redis 0%. Per-service latency dashboards would have flagged postgres and
cart as "slow" too; aggregated critical paths tell you what to optimize (Uber's CRISP does exactly
this over millions of Jaeger traces). Collectors also derive per-edge RED metrics and service maps
from spans, and **exemplars** (OpenMetrics) attach a trace id to individual histogram observations,
so the p99 spike on a dashboard links straight to a slow trace (exercise 7).

**When not to use tracing:** a monolith or a batch pipeline gains little over logs with a request
id. And every hop must propagate: one proxy that drops the header splits the tree; queues carry the
context in message headers, and the consumer's span *links* to the producer's.

## 10. Sampling traces: head vs tail

**The problem.** 10,000 req/s x 10 spans x ~500 bytes = 50 MB/s, 4.3 TB a day. You must sample,
but the traces you need (errors, slow ones) are rare.

- **Head sampling** decides at the root and propagates the decision in the `traceparent` flag
  (`execute` derives it from the trace id, so any service can recompute it). Cheap and consistent,
  but blind: it keeps errors at rate $p$ like everything else. Dapper's first production version
  sampled 1 in 1,024.
- **Tail sampling** buffers each trace in a collector until it completes, then keeps every error,
  every slow trace, and $p$ of the rest. Costs: buffer memory (50 MB/s x 30 s = 1.5 GB for a
  30-second decision window) and routing all spans of a trace to one collector (consistent hashing
  on the trace id, [`../partitioning/`](../partitioning/)).
- **Independent coins per service** are broken. Independent chances multiply: if every service keeps
  its span with chance 1/2, a trace of two spans is complete with chance 1/4, and a trace of $k$
  spans with probability $p^k$.

On 20,000 simulated checkouts (305 errors, 1.52%; p99 224.1 ms):

| Policy | Traces stored | Error traces kept |
|---|---|---|
| head, $p = 0.01$ | 0.92% | 1.3% (expected ~3 of 305; got 4) |
| head, $p = 0.1$ | 9.68% | 10.8% |
| tail: errors + slower than p99, then $p = 0.01$ | 3.38% | **100%** |
| tail: errors + slower than p99, then $p = 0.1$ | 11.91% | **100%** |
| independent coin per service, $p = 0.5$ | 99.9% have *some* span | complete: 0.08% (expected: $0.5^{10}$ = 0.10%) |

![Head vs tail sampling](images/sampling.svg)

**What to look at:** left, head sampling keeps errors in proportion to what it stores: to keep 90% of
errors, store 90% of traces (a straight diagonal, bent here by the logarithmic x axis). Tail sampling
keeps 100% of errors from a floor of ~2.5% of traffic (1.5% errors + 1% slower than p99), and $p$
only adds a baseline out of the other 97.5%. Right, with a coin per service a 10-span trace at
$p = 0.9$ is complete only 35% of the time (orange circles measured on checkout traces); a propagated
decision (dashed) keeps every sampled trace whole. Practical designs combine a small head-sampled
baseline, force-keep flags for interesting requests, and a tail-sampling collector tier, and record
the sampling probability in each span so counts can be re-weighted (section 8).

## 11. SLIs, SLOs and error budgets

**The problem.** Product wants features, operations wants stability, and every outage review
becomes an argument about "reliable enough". An SLO turns it into arithmetic agreed in advance.

- **SLI**: good events / valid events, measured as close to users as possible: non-5xx responses /
  all responses; requests under 300 ms / all requests (exact with a bucket boundary at 300 ms);
  freshness, correctness, durability.
- **SLO**: the SLI's target over a window ("99.9% over a rolling 30 days"). **SLA**: a contract with
  penalties, looser than the SLO.
- **Error budget**: $1 - \text{SLO}$ of the window's events, *spendable* on deploys, experiments and
  migrations.

| SLO | Budget | Full-outage time per 30 days | per year |
|---|---|---|---|
| 99% | 1% | 7.2 h | 3.65 days |
| 99.9% | 0.1% | **43.2 min** | 8.8 h |
| 99.95% | 0.05% | 21.6 min | 4.4 h |
| 99.99% | 0.01% | 4.32 min | 52.6 min |
| 99.999% | 0.001% | 26 s | 5.3 min |

Budgets are in requests, not minutes: 10% errors for 432 minutes spends the same 99.9% budget as a
total outage for 43.2. **Choosing the number:** dependencies multiply (without fallbacks, three
serial dependencies at 99.9% give $0.999^3 = 0.997$, that is 99.7%, if they fail independently, and
99.9% at the very best, if they always fail together, [`../reliability/`](../reliability/)); users
cannot see past their own network, so extra nines beyond it cost a lot and buy little; and a tighter
SLO than needed slows every team. An **error budget policy**, agreed by product and engineering
leadership before the first incident, gives the SLO teeth: when the budget is gone, freeze
non-critical launches and prioritize reliability work until it recovers.

In the healthy but noisy month of `slo.hpp` (0.02% background errors, two short deploy blips a day)
the service spends **28%** of its budget with no incident at all. 20 of these 28 percentage points
come from the background alone ($0.0002 / 0.001 = 0.2$). That is what the budget is for.

## 12. Alerting on SLOs: multiwindow, multi-burn-rate

**The problem.** "Page if errors > 0.1% over 5 minutes" sends 60 pages in a healthy month. "Page if
the 30-day ratio > 0.1%" pages days late. You want fast pages for fast burns, slow ones for slow
burns, none for blips, and pages that stop soon after the fix.

```math
\text{burn rate } B = \frac{\text{error ratio}}{1 - \text{SLO}},
\qquad
\text{budget consumed in window } w = B \times \frac{w}{\text{period}}
```

30 days are 720 hours. At burn rate 1 every hour uses 1/720 of the budget, so it lasts exactly the
30 days; at burn rate $B$ every hour uses $B$ times as much, so $B = 14.4$ spends it all in
$720/14.4 = 50$ hours. Solving the second formula for $B$ gives the Google SRE workbook's parameters
("Alerting on SLOs", 2018) for a 720-hour period:

| Severity | Long window | Short window | Budget consumed | $B$ = fraction x 720 h / window | Error ratio at 99.9% |
|---|---|---|---|---|---|
| page | 1 h | 5 min | 2% | $0.02 \times 720 / 1 = \mathbf{14.4}$ | 1.44% |
| page | 6 h | 30 min | 5% | $0.05 \times 720 / 6 = \mathbf{6}$ | 0.6% |
| ticket | 3 days | 6 h | 10% | $0.10 \times 720 / 72 = \mathbf{1}$ | 0.1% |

A rule fires when the error ratio over the long **and** the short window both exceed
$B(1 - \text{SLO})$ (`evaluate()` in `slo.hpp`). The long window gives significance; the short one
(1/12 of it) makes the alert stop within minutes of the fix.

**Detection time.** The error ratio jumps from about 0 to $e$ while traffic is flat. After $t$
minutes the long window of $w$ minutes holds $t$ bad ones, so its average is $e \cdot t / w$. The
rule fires when this reaches $B(1 - \text{SLO})$. Solve for $t$ (valid while $t \le w$, when the
window is not yet full of bad minutes):

```math
t_{\text{detect}} = \frac{B (1 - \text{SLO})\, w}{e}
\quad\Longrightarrow\quad
\text{budget spent at detection} = \frac{e \cdot t_{\text{detect}}}{(1 - \text{SLO}) \cdot \text{period}} = \frac{B\, w}{\text{period}}
```

So **a burn-rate page always fires after the same budget is spent**, whatever the severity: 2% for
the 1-hour rule, 5% for the 6-hour rule. A total outage fires the 1-hour rule after
$14.4 \times 0.001 \times 60 = 0.86$ minutes; 2% errors after 43.2 minutes; 1% never (below 1.44%: the 6-hour
rule's job, after 216 minutes). The check confirms the simulation fires at $\lceil t \rceil$: 1, 9
and 29 minutes for 100%, 10% and 3% errors (formula 0.86, 8.64, 28.8), with 2.0–2.3% spent.

![Burn-rate detection time](images/burn_rate_detection.svg)

**What to look at:** left, detection time vs error ratio. Both axes are logarithmic, so the formula
is a straight line down: ten times the error ratio, a tenth of the time. The simulated circles lie
on it, and each rule starts at its minimum detectable error ratio. The naive 5-minute rule (grey) is
fastest by far, which is its problem. Right, budget spent at firing: flat at 2%, 5% and 10% (the
workbook table), and 0.012% for the naive rule: it pages for events that matter to nobody.

![Burn-rate timeline](images/burn_rate_timeline.svg)

**What to look at:** a simulated day with a 35-minute outage at 4% errors, then a 5-hour slow burn
at 1%. The 1-hour and 6-hour windows ramp linearly; the 5- and 30-minute windows track the minute
data. When each rule pages (`./run observability/make_figures` prints these):

| Rule | 35-min outage at 4% | 5-h slow burn at 1% |
|---|---|---|
| 1 h @14.4x alone | fires at +21 min (2.6% spent), **keeps paging 38 min after the fix** | silent (it spent 9.3%) |
| 1 h / 5 min @14.4x | fires at +21 min, **stops 3 min after the fix** | silent |
| 6 h / 30 min @6x | silent (the outage spent 4.4%) | fires at +225 min (7.3% spent), stops 12 min after |

The short window turns a 38-minute stale page into a 3-minute one, and you need *both* page rules:
the slow burn (1% < 1.44%) spent more budget than the outage. (The formula says 216 minutes and 5%;
the burn ran at peak traffic, so more requests, and more budget, per minute.)

![Alert strategies compared](images/alert_strategies.svg)

**What to look at:** five strategies on the same six simulated months, each with 12 random incidents
(error ratio 0.05–30%, 3 minutes to 6 hours) plus diurnal traffic and deploy blips. An incident is
"significant" if it spent at least 2% of the monthly budget. **Precision** = real pages / all pages;
**recall** = significant incidents that paged / all significant incidents.

| Strategy | Pages | Precision | Recall | Median detection | Median reset |
|---|---|---|---|---|---|
| ratio > SLO (0.1%) over 5 min | 499 | 31% | 100% | 0 min | 4 min |
| ratio > 10x SLO over 5 min | 284 | 25% | 90% | 0 min | 4 min |
| 1 h @14.4x, single window | 26 | 100% | 83% | 14 min | 46 min |
| 1 h / 5 min @14.4x | 26 | 100% | 83% | 14 min | **3 min** |
| workbook: 1 h/5 min @14.4x + 6 h/30 min @6x | 28 | 100% | **90%** | 16 min | 24 min |

The naive rules catch everything instantly and are useless: 499 pages, more than two-thirds for
nothing. Burn-rate rules page 26–28 times, every one real; the 6-hour rule buys recall on slow burns
(83% → 90%) at the price of slower resets; the remaining misses are slow burns for the 3-day ticket.
Burn-rate alerting deliberately trades detection speed on small incidents for precision; a total
outage still pages within a minute.

**Low traffic.** At 10 requests an hour one failure is 10% errors (100x burn), so a single failed
request pages. This happens whenever the hour holds at most $1 / 0.0144 = 69$ requests. Require a
minimum event count, add synthetic probes, group small services into one SLO, or use a time-based
("bad minutes") SLO. **When not to use burn rates:** certificate expiry, disks filling up, missed
backups: use cause-based tickets with lead time.

## 13. Alerts people trust, dashboards that work, and on-call

**The problem.** The on-call engineer gets 40 pages a week, 35 of them noise, and starts
acknowledging without looking. The 36th is the real outage.

Every page must be **urgent**, **actionable** (a runbook says what to do), **user-visible** (a
symptom) and **novel** (not the same page as yesterday; fix or automate it) (SRE book, "Monitoring
Distributed Systems"). Everything else is a ticket or a dashboard.

| | Symptom-based (SLO burn) | Cause-based (CPU > 90%, replica lag, pod restarts) |
|---|---|---|
| Fires when users are fine? | rarely | often (batch jobs, failovers, autoscaling) |
| Misses real outages? | rarely | often (a deadlock at 5% CPU, a bad config at normal load) |
| Use for | **paging** | dashboards, tickets, auto-remediation |

The alert pipeline (Alertmanager, PagerDuty and peers) provides **dedup**, **grouping** (50 hosts
failing alike = one page), **inhibition** (region down: do not also page every service in it),
**silences**, **routing** to the owning team and **escalation**. Every page links a runbook and a
pre-filtered dashboard.

**Dashboards** mirror how you debug: (1) SLO overview per user journey, budget left, burn rate;
(2) service RED with **deploy and config-change markers** on every graph; (3) USE per resource and
dependency; (4) links to traces and event queries for the time range. Avoid 60-panel walls, averages
without percentiles, per-host p99 lines at 500 hosts (plot the merged p99 and the worst five), and
dashboards that depend on what they monitor (section 17, AWS Kinesis).

**On-call health.** The SRE book ("Being On-Call") argues for a low incident load per shift (on the
order of a couple of incidents per 12-hour shift) so each gets a proper response and postmortem, and
for capping operational work at about half of engineers' time. Track pages per shift, the
actionable fraction and time to acknowledge; review pages weekly; delete alerts nobody acts on.

## 14. Incident response and blameless postmortems

**The problem.** A SEV1 starts; twelve people join, five change production at once, nobody updates
customers, and later nobody can reconstruct what was done when.

**Roles** (from the Incident Command System, described in the SRE book's "Managing Incidents"):
the **incident commander** coordinates, sets priorities and decides (e.g. "roll back now"), and does
not debug; the **ops lead** is the only one changing production; the **comms lead** owns the status
page and stakeholder updates on a fixed cadence; a **scribe** keeps the timeline. **Severity** is set
by user impact (an illustrative scale: SEV1 core function down or data loss for many users; SEV2
major degradation or an outage for a subset; SEV3 minor, workaround exists; SEV4 no user impact).

```mermaid
stateDiagram-v2
    [*] --> Detected: alert or user report
    Detected --> Triaged: IC assigned, severity set
    Triaged --> Mitigating: roles assigned, comms started
    Mitigating --> Mitigated: user impact stopped
    Mitigated --> Resolved: root cause fixed or risk removed
    Resolved --> Postmortem: within days
    Postmortem --> [*]: action items owned and tracked
    Mitigating --> Triaged: severity changes
```

**Mitigate first, understand later**: roll back, flip the flag, drain the cell or region, shed load.
An unnecessary rollback is cheap; an extra hour of outage while debugging is not. Hence "what
changed in the last hour?" is the first question. Measure response (time to detect, acknowledge,
mitigate, resolve) as **distributions**: incident durations are heavy-tailed, so a quarterly mean is
dominated by one or two incidents: nine incidents of 10 minutes and one of 10 hours have a mean of
69 minutes, which describes none of them (an argument the Verica Open Incident Database report made
publicly).

**Blameless postmortems** for every SEV1/SEV2 and every page that spent meaningful budget. Assume
people acted reasonably given what they knew; "human error" starts the investigation, it does not
end it. Contents: impact in numbers (requests failed, budget spent); a timeline including when the
first *signal* appeared vs when a human knew (that gap is a monitoring finding); root cause and
contributing factors; what went well, badly, and where you got lucky; action items with owners that
remove a *class* of failure rather than "be more careful".

## 15. Continuous profiling, and the cost of observability

**Continuous profiling.** Metrics say CPU is 80%, traces say which call is slow, neither says which
*function* burns the CPU. A sampling profiler records stacks ~100 times a second into a **flame
graph** (Brendan Gregg; width = share of samples). Run fleet-wide at negligible overhead
(Google-Wide Profiling, IEEE Micro 2010), it finds the most expensive functions (often
serialization, compression, allocation, logging itself), diffs deploys, and, with a span-id label,
explains one slow request. eBPF profilers need no code changes.

**The cost of observability** for a service at 10,000 req/s (10,000 x 86,400 s x 30 days =
$2.59 \times 10^{10}$ requests a month), with **assumed** prices (vendors and self-hosting differ
widely; the shape is the point):

| Signal | Volume assumption | Per month | Assumed price | Cost | Main lever |
|---|---|---|---|---|---|
| Logs / events, 100% | 1 KB per request | 25.9 TB | \$0.50 / GB | ~\$13,000 | dynamic sampling to 5%: ~\$650 |
| Traces, 100% | 10 spans x 500 B | 130 TB | \$0.50 / GB | ~\$65,000 | tail sampling to ~3.5%: ~\$2,300 |
| Metrics | 200,000 active series, 10 s | ~71 GB (1.37 B/point) | \$0.05 / series | ~\$10,000 | labels, cardinality budgets |

Logs and traces scale with **traffic** (lever: sampling with weights); metrics scale with
**cardinality** (lever: labels; the bytes are tiny thanks to section 7); retention multiplies
everything. Make the cost visible per team and treat an unbounded label or a hot-loop DEBUG log as an
incident.

## 16. Experiments: measuring the effect of a change

**The problem.** A redesign ships on Monday; checkout conversion is up 1.4% by Friday. A marketing
campaign also started that week, and so did the holiday season. Before/after comparisons cannot
separate the change from everything else that moved. A **randomized controlled experiment** can:
assign units at random, so the only systematic difference between the groups is the change. Most
ideas fail: Kohavi reports that at Microsoft about a third of tested ideas improved their target
metric, a third did nothing and a third made it worse (fewer succeed on mature products such as
Bing). Every mistake below ships a wrong decision with a p-value attached. (A **p-value** says how
often chance alone, with no real effect, would give a difference at least as large as the one you
see. Below 0.05 people call a result "significant".)

```mermaid
flowchart LR
    Cfg["Experiment config<br/>salt, split, metrics"] --> Assign["assign: hash of salt and user"]
    Req["Request with user id"] --> Assign
    Assign --> Code["Code path A or B"]
    Code -->|"exposure event at the<br/>point of divergence"| Log["Event log"]
    Code -->|"metric events"| Log
    Log --> Pipe["Daily pipeline<br/>join exposures and metrics"]
    Pipe --> SRM["SRM gate"]
    SRM -->|"pass"| Stats["Stats: delta, CI,<br/>CUPED, guardrails"]
    SRM -->|"fail"| Stop["Block the readout"]
```

**Randomization unit and assignment.** Randomize at the unit that experiences the change (usually
the user; a session or page view only for changes users cannot notice across visits) and analyse at
that unit. `assign()` needs no assignment table, only a hash (`unit_hash()`):

```cpp
const std::string digest = sha256(salt + ":" + unit);  // uniform in [0, 1), sticky
return static_cast<double>(from_be(digest.substr(0, 8)) >> 11) / 9007199254740992.0;  // 2^53
```

Keep the top 53 bits, not all 64: a double holds 53, so dividing a 64-bit integer by $2^{64}$ can
round up to exactly 1.0, breaking the $[0, 1)$ contract (a 100% rollout's `u < 1.0` would then
exclude that user). The same bucketing is explained in [`architecture` section
13](../architecture/README.md#13-feature-flags-and-dynamic-configuration-release-without-a-deploy).

A fresh salt per experiment makes assignments independent (two salts over 20,000 users: a chi-square
test for independence gives p = 0.68, nothing unusual; the test is explained under SRM below).
Reusing a salt is the classic carryover bug: every treatment user of A is also in B's treatment
(chi-square 20,000, the negative control), so B measures A's leftovers too. Many experiments run on
the same users at once in layers of independent salts (Google's overlapping-experiment
infrastructure, Tang et al., KDD 2010); mutually exclusive changes share a layer.

**Ratio metrics: randomize by user, analyse per page view.** Click-through per page view, revenue
per session and latency per request all divide by something that is not the randomization unit. If
page views were independent trials, the noise would be easy: the average of $n$ independent yes/no
trials with success rate $R$ has variance $R(1-R)/n$. But one user's page views share that user's
habits, so this binomial formula understates the noise. Work with users instead, who are independent
of each other. Let $Y$ be the clicks and $N$ the page views of one user, and let a bar mean the
average over the $n$ users: $\hat R = \bar Y / \bar N$. Its error is
$\hat R - R = (\bar Y - R \bar N) / \bar N$, and for many users $\bar N$ is close to its true mean
$\mu_N$. So the noise of $\hat R$ is the noise of the average of $Y - R N$, divided by $\mu_N$. This
is the **delta method** (Deng, Knoblich and Lu, KDD 2018):

```math
\mathrm{var}(\hat R) \approx \frac{\mathrm{var}(Y - R N)}{n\,\mu_N^2} = \frac{\sigma_Y^2 - 2R\,\sigma_{YN} + R^2\sigma_N^2}{n\,\mu_N^2}
```

where $\sigma_Y^2$ and $\sigma_N^2$ are the variances of $Y$ and $N$ between users and $\sigma_{YN}$
is their covariance. `ratio_aa_experiments()` tests it on 500 **A/A tests**, in which both arms get
the same thing, so every "win" is false. 1,000 users per arm; 20% are engaged (they click 30% of
their 9.5 views on average) and 80% casual (3% of 2.54 views), which gives a click-through rate
(CTR) of 0.160:

| Variance | Standard error of $\hat R$ | A/A false positives at 1.96 |
|---|---|---|
| Measured spread over 1,000 arms (truth) | 0.0090 | — |
| `delta_method_ratio()` | 0.0090 | 5.8% |
| Page views as independent trials (`naive_ratio_var`) | 0.0059 (0.65x) | **20.8%** |

The delta method costs one pass over per-user sums and agrees with a user-level bootstrap (Deng et
al. compare the two) at a fraction of its compute. **When not to:** if the page view itself is
randomized (users then see both arms, only acceptable for invisible changes), the per-view
binomial is right.

**Exposure logging and triggering.** Log an exposure where the code paths diverge, in **both** arms
(control logs "would have seen the new checkout"), and analyse only triggered users. If a fraction
$q$ = 10% of users reach the change, a 5% effect among them is 0.5% overall with almost the same
noise. The users needed grow as 1 / effect² (the sample-size formula under "Power" below), so the
untriggered analysis needs about $1/q^2 = 100$ times the *analysed* users. The triggered analysis
must also collect its users from all traffic, so in traffic or duration the gap is up to $1/q = 10$
times (less when untriggered users' metric is quieter than the triggered users').

**Sample-ratio mismatch (SRM): the trust check.** If you configured 50/50, the counts you analyse
must look like 50/50. A chi-square goodness-of-fit test, run before anyone reads the results:

```math
\chi^2 = \sum_{\text{arms } i} \frac{(O_i - E_i)^2}{E_i}
```

$O_i$ is the observed number of users in arm $i$ and $E_i$ the expected one. How large does it get?
Say $N$ users are split into two arms of $N/2$, and one arm loses a fraction $\ell$ of its users.
The total drops by $\ell N/2$, so each expected count drops by half of that, and both observed
counts end up $\ell N/4$ away from it:

```math
\chi^2 \approx 2 \times \frac{(\ell N/4)^2}{N/2} = \frac{N \ell^2}{4}
```

`srm_scenario()`: a treatment with **no effect** crashes on slow devices before its exposure event
fires, and slow devices belong to the least engaged users (2% of the arm, all from the bottom
quarter):

| | Control | Treatment | SRM test | Naive readout |
|---|---|---|---|---|
| 400,000 users, 50/50 | 199,961 | 196,046 (49.51%) | $\chi^2 = 38.7$, **p = 4.9e-10** | "+1.44% sessions, p = 1.6e-6": a win that does not exist |

At $p < 0.001$ ($\chi^2 > 10.8$) the smallest detectable loss is $\ell \approx \sqrt{43/N}$ (solve
$N \ell^2/4 = 10.8$): 1.0% of an arm at 400,000 users, 0.2% at 10 million. Fabijan et al. (KDD 2019)
found SRMs in about 6% of Microsoft's experiments and report about 10% of triggered analyses at
LinkedIn; causes include bots filtered differently per arm, crashes and redirects before logging,
and changes that alter what counts as a user. Practitioners use strict thresholds (p < 0.001 or
lower) because the test runs on every experiment.

**Peeking.** A dashboard shows the p-value every day; the team stops the first day it dips below
0.05. The test statistic $z$ is the difference between the arms divided by its standard error. With
no real effect a single look finds it outside ±1.96 in 5% of the experiments, and each further look
is another chance to cross that line. `crossing_probability()` computes the exact chance with the
recursion of Armitage, McPherson and Rowe (1969): the density of the running sum is convolved with
one more day of data and cut at the boundary, look by look. `peeking_simulation()` runs 4,000 A/A
tests (1,000 users per arm per day, 5% conversion):

| Looks at $\lvert z \rvert > 1.96$ | 1 | 2 | 5 | 10 | 20 |
|---|---|---|---|---|---|
| False positive rate, exact (recursion) | 5.0% | 8.3% | 14.2% | 19.3% | **24.8%** |
| Simulated A/A tests | 5.4% | 9.0% | 14.6% | 20.3% | 25.5% |

![Peeking inflates false positives](images/peeking.svg)

**What to look at:** left, the false positive rate climbs with every look, simulation on the exact
curve: daily peeking for 20 days finds a "significant" difference in a quarter of the experiments
that changed nothing, half of them as a win and half as a loss, so about 1 in 8 would ship as a win.
The green squares are **Pocock** boundaries found by bisection on the same recursion (2.178 for 2
looks, 2.413 for 5, 2.555 for 10, matching the published tables), which bring the rate back to ~5%.
Right, 60 A/A paths: **12 (red) crossed 1.96 on some day** (20%, near the 24.8% expected), and 10
of them end back inside it, so a single look on day 20 would have called only 2. For 20 planned looks
**Pocock** needs 2.67 every day (green); **O'Brien-Fleming** (blue) starts at 9.5 and ends at 2.13,
spending almost no alpha early, so its final look stays close to a fixed-horizon test (with 5
looks: 4.56 on day 1 down to 2.04). Pocock stops early more easily; O'Brien-Fleming loses less
power at the end.

Your options: a **fixed horizon** (compute $n$ up front and look once), a **group-sequential**
design (a few planned looks with Pocock or O'Brien-Fleming boundaries; alpha-spending functions
generalize them to unplanned look times), or **always-valid p-values** (the mixture sequential
probability ratio test of Johari et al., KDD 2017, behind Optimizely's sequential engine) when
people *will* look continuously. Each costs some power compared with one well-planned look.

**Power and sample size.** How many users do you need? Let $\sigma$ be the standard deviation of the
metric between users and $\delta$ the smallest effect you want to detect. $\alpha$ is the false
positive rate you accept, and power, $1 - \beta$, is the chance to detect an effect of size $\delta$
that is really there. $z_q$ is the value that a standard normal variable stays below with
probability $q$. For a two-sided test at $\alpha$ = 5% with 80% power, per arm:

```math
n = \frac{2 (z_{1-\alpha/2} + z_{1-\beta})^2 \sigma^2}{\delta^2} = \frac{2 (1.96 + 0.84)^2 \sigma^2}{\delta^2} \approx \frac{16 \sigma^2}{\delta^2}
```

`required_sample_size(3, 0.6)` = 393 users per arm; 300 simulated experiments at that size detect
the effect 77% of the time (80% expected; the check allows ±7 points). For a 5% conversion rate and a 2%
relative lift ($\delta = 0.001$, $\sigma^2 = 0.0475$): $16 \times 0.0475 / 10^{-6} = 760{,}000$ users
per arm. Small effects on rare events are expensive, which is why variance reduction matters.

**CUPED** (Deng, Xu, Kohavi and Walker, WSDM 2013). Much of a user's metric during the experiment is
predictable from the same metric *before* it. Subtract the predictable part ($X$ is the metric
before the experiment, $Y$ during it, $\rho$ their correlation):

```math
Y_{\text{cuped}} = Y - \theta (X - \bar{X}),
\qquad
\theta = \frac{\mathrm{cov}(X, Y)}{\mathrm{var}(X)},
\qquad
\mathrm{var}(\bar{Y}_{\text{cuped}}) = \mathrm{var}(\bar{Y}) \, (1 - \rho^2)
```

Because $X$ is measured before assignment, $\bar{X}$ is the same in expectation in both arms and
the adjusted difference stays unbiased; only the noise shrinks. `cuped_estimate()` pools both arms
to estimate $\theta$. Over 500 simulated experiments per $\rho$ (100 users per arm):

| $\rho$ (pre vs in-experiment) | 0.0 | 0.3 | 0.5 | 0.7 | 0.9 |
|---|---|---|---|---|---|
| var(CUPED) / var(plain), measured | 0.992 | 0.931 | 0.759 | 0.500 | 0.171 |
| $1 - \rho^2$ | 1.000 | 0.910 | 0.750 | 0.510 | 0.190 |

![CUPED variance reduction](images/cuped.svg)

**What to look at:** left, measured variance ratios on the $1 - \rho^2$ curve; the ratio is also the
fraction of users (or days) you need for the same power: 393 users per arm without CUPED, 201 with
it at $\rho = 0.7$ (simulated power 0.79). Bing reported about 50% variance reduction for
queries-per-user with two weeks of pre-period data, but under 5% for revenue per user, whose
pre/post correlation is low. The check reruns 8,000 experiments: mean estimate 0.3007 ± 0.0037 for
a true 0.300, 94.8% interval coverage. (Pooling both arms to estimate $\theta$ lets the effect leak
into $\theta$, a finite-sample bias of about $-\delta/(2n)$: −0.0015 here, invisible at real
sample sizes.) Right, the trap: adjust for a covariate measured **during** the
experiment that the treatment itself moves (the change works by raising sessions, and you adjust
revenue for in-experiment sessions) and the estimate collapses from the true 0.300 to −0.008. Use
only pre-assignment covariates; a simple choice for users with no history is to set their X to the mean,
which leaves them unadjusted.

**Guardrails and metric hygiene.** One **overall evaluation criterion** decides; **guardrail
metrics** (latency p99, error rate, crash rate, revenue, unsubscribes, plus the SRM check) can only
block a launch. Tie guardrails to SLOs: a ramp that burns error budget (section 12) is stopped
automatically. Run whole weeks to average out the weekly cycle, and watch for novelty effects
that fade.

**Many metrics: control the false discovery rate.** A scorecard of 20 metrics at $\alpha$ = 5% is 20
chances per experiment to "find" something. `multiple_metrics_simulation()`: 20 independent metrics,
4 truly moved ($z$ shifted by 3), 2,000 experiments:

| Rule | P(any false win) | False discovery rate | Power |
|---|---|---|---|
| None: every $p < 0.05$ | 56% ($1 - 0.95^{16}$) | 16.3% | 85% |
| Bonferroni: $p < 0.05/20$ | 3.3% | 1.4% | 49% |
| **Benjamini-Hochberg**, $q$ = 5% | 12.9% | **3.8%** | 62% |

`benjamini_hochberg()` (1995) sorts the $m$ p-values and rejects the $k$ smallest, $k$ the largest
rank with $p_{(k)} \le kq/m$ (with 20 metrics the third smallest is compared with 3 x 5% / 20 =
0.75%). The expected share of false wins among declared wins is then at most $q m_0/m$, where $m_0$
is the number of metrics that did not move (4% here: 16 of 20), for independent or positively
dependent metrics. Bonferroni bounds the chance of *any* false win, which a scorecard rarely needs,
and pays for it in power. Use BH across secondary metrics and segments; keep the one pre-registered
OEC at its planned $\alpha$.

**Interference.** The analysis assumes one unit's outcome does not depend on another's assignment.
Marketplaces break that (treated riders take the drivers control riders would have had), as do
social features (a treated user's messages reach control users) and shared infrastructure (a
treatment that burns CPU slows control requests on the same hosts). Randomize clusters instead
(regions, graph communities) or run **switchbacks**: DoorDash described flipping a pricing policy
per region every 30 minutes and analysing region-time units rather than deliveries. Fewer, larger
units mean wider intervals, and carryover between windows needs burn-in periods.

**When not to run an A/B test:** when traffic cannot reach the power you need in a sensible time
(use qualitative research or accept a larger detectable effect), for one-way or legally mandated
changes, and for infrastructure changes better validated by a canary with SLO guardrails.

## 17. Case studies

### Google Dapper: tracing a planet-scale RPC fleet

- **Context:** Google's services were deep trees of RPCs owned by many teams across many machines.
- **Problem:** Nobody could tell which service made a request slow, and hand-instrumenting every
  service was not an option.
- **What they did:** Trace and span ids in a few ubiquitous libraries (RPC, threading, control
  flow), so propagation was transparent to application code (section 9); spans written to local
  logs and collected *out of band* into Bigtable, so tracing never sat on the request path; the
  first production version sampled 1 in 1,024 traces (head sampling, section 10), later adaptive.
- **Trade-off / what it cost:** Head sampling makes rare events rare in the data too; out-of-band
  collection delays traces.
- **Lesson for your interviews:** "Propagate context in the shared RPC library, collect out of band,
  and sample: tracing must cost almost nothing on the request path or it will be turned off."
- **Source:** Sigelman et al., *Dapper, a Large-Scale Distributed Systems Tracing Infrastructure*,
  Google Technical Report, 2010.

### Facebook Gorilla: an in-memory TSDB from two compression tricks

- **Context:** Facebook's Operational Data Store (ODS) held its monitoring time series in HBase and
  fed dashboards and alerts across the company.
- **Problem:** Queries over recent data were too slow for interactive debugging and automated
  analysis; most queries hit the last few hours.
- **What they did:** Gorilla, a write-through in-memory cache of the last 26 hours in front of
  HBase, made affordable by delta-of-delta timestamps and XOR values (section 7, `gorilla.hpp`):
  1.37 bytes per point on average instead of 16. The paper reports 73x lower query latency and 14x
  higher throughput than the HBase-backed store, favouring availability over strict durability.
  Later open-sourced as Beringei.
- **Trade-off / what it cost:** Compression is per series and sequential (decode from the block
  start); random float noise barely compresses; long-term history stays in the slower store.
- **Lesson for your interviews:** "Monitoring data is regular in time and slow-changing in value;
  exploit both and the hot window fits in RAM. Monitoring may drop a few points but must stay up."
- **Source:** Pelkonen et al., *Gorilla: A Fast, Scalable, In-Memory Time Series Database*, VLDB
  2015.

### Datadog DDSketch: percentiles you can merge

- **Context:** Datadog ingests latency distributions from very many hosts and must answer p50 to
  p99.9 at any aggregation (per host, service, tag, time range).
- **Problem:** Existing sketches gave rank-error guarantees (useless on long tails, where p99 and
  p99.5 can differ by 2x), were not fully mergeable, or needed the value range in advance.
- **What they did:** DDSketch: log-spaced buckets with $\gamma = \frac{1+\alpha}{1-\alpha}$,
  relative error at most $\alpha$ for every quantile, exact merges by adding counts, and a bounded
  variant that collapses the lowest buckets (section 5, `DDSketch` in `sketches.hpp`). Open source
  in several languages.
- **Trade-off / what it cost:** Values near zero need special handling; collapsing sacrifices the
  low quantiles; a logarithm per insert.
- **Lesson for your interviews:** "For latency, ask for relative error and mergeability. Log buckets
  give both; average-of-percentiles gives neither."
- **Source:** Masson, Rim and Lee, *DDSketch: A Fast and Fully-Mergeable Quantile Sketch with
  Relative-Error Guarantees*, VLDB 2019; Datadog engineering blog, 2019.

### Google SRE workbook: alerting on SLOs

- **Context:** Google SRE teams page on SLOs rather than on resource thresholds.
- **Problem:** Simple SLO alerts either page on every blip (short windows) or detect too late and
  keep firing long after recovery (long windows).
- **What they did:** The workbook walks through six alerting designs of increasing quality and lands
  on **multiwindow, multi-burn-rate** alerts: page on 2% of the budget burned in 1 hour (14.4x, with
  a 5-minute short window) or 5% in 6 hours (6x, 30 minutes), ticket on 10% in 3 days (1x, 6 hours).
  Section 12 derives the table and `slo.hpp` reproduces its behaviour: 100% precision on six
  simulated months, 3-minute resets, while a naive threshold paged 499 times.
- **Trade-off / what it cost:** More rules to reason about; slow detection of small incidents by
  design; poor behaviour at very low traffic.
- **Lesson for your interviews:** "Alert on budget burn, not on raw error rates: long window for
  significance, short window for reset, two speeds for fast and slow burns."
- **Source:** Beyer, Murphy, Rensin, Kawahara and Thorne (eds.), *The Site Reliability Workbook*,
  chapter "Alerting on SLOs", O'Reilly, 2018.

### Uber: Jaeger for traces, M3 for metrics

- **Context:** Uber grew to thousands of microservices across several data centers.
- **Problem:** Requests crossed so many services that latency and failures were hard to attribute;
  the metrics pipeline outgrew its earlier Graphite-based setup.
- **What they did:** Jaeger, a Dapper/Zipkin-style tracer (section 9), open-sourced in 2017, a
  graduated CNCF project since 2019. Later CRISP computes the critical path of every trace (as
  `critical_path()` does) and aggregates millions per endpoint across roughly 40,000 endpoints to
  find which downstream calls set end-to-end latency. M3 (M3DB storage, aggregation tier,
  Prometheus-compatible query), open-sourced in 2018, compresses with a Gorilla-derived scheme
  (section 7) and downsamples for long retention.
- **Trade-off / what it cost:** An in-house observability stack needs a dedicated platform team.
- **Lesson for your interviews:** "At a few thousand services, observability is a platform with its
  own SLOs, capacity planning and cardinality controls."
- **Source:** Uber Engineering blog: *Evolving Distributed Tracing at Uber Engineering* (2017) and
  *M3: Uber's Open Source, Large-scale Metrics Platform for Prometheus* (2018); Zhang et al.,
  *CRISP: Critical Path Analysis of Large-Scale Microservice Architectures*, USENIX ATC 2022.

### Facebook Scuba and Honeycomb: wide events

- **Context:** Facebook's Scuba stored sampled, wide, structured events in memory and let engineers
  slice them by any column within seconds. Honeycomb's founders had used Scuba at Facebook and
  built a commercial system around the same idea.
- **Problem:** Pre-aggregated metrics cannot answer high-cardinality questions ("which build,
  which customer") during novel incidents.
- **What they did:** One wide event per unit of work with many fields, a columnar store, sampling
  with recorded sample rates (dynamic and tail-based; Honeycomb's open-source Refinery proxy), and
  tools like BubbleUp that compare field distributions between failing and healthy events (section
  8, `find_needle()`).
- **Trade-off / what it cost:** Event volume scales with traffic, so sampling is mandatory; ad hoc
  queries over raw events are costlier than reading a precomputed counter.
- **Lesson for your interviews:** "Metrics tell you that something is wrong; wide events with
  high-cardinality fields tell you for whom and why."
- **Source:** Abraham et al., *Scuba: Diving into Data at Facebook*, VLDB 2013; Majors, Fong-Jones
  and Miranda, *Observability Engineering*, O'Reilly, 2022.

### Microsoft Bing and ExP: CUPED and the SRM gate

- **Context:** Microsoft's experimentation platform (ExP) runs controlled experiments at large
  scale for Bing and other Microsoft products.
- **Problem:** At Bing's scale the effects worth shipping are small, so key metrics needed more
  users or longer runs than teams could afford; and broken experiments (lost telemetry, skewed
  assignment) produced confident, wrong readouts.
- **What they did:** CUPED (section 16, `cuped_estimate()`): adjust each user's metric by the same
  metric from before the experiment; the paper reports about 50% variance reduction on Bing queries
  per user (45%, 52% and 49% in three experiments), like doubling traffic. And automated trust
  checks led by SRM: a study of Microsoft's experiments found a sample-ratio mismatch in about 6% of
  them, with a taxonomy of root causes.
- **Trade-off / what it cost:** CUPED needs per-user history (nothing for new users, under 5% for
  revenue per user, whose pre/post correlation is low); an SRM gate blocks readouts until someone
  finds the cause.
- **Lesson for your interviews:** "Check the sample ratio before reading any result; to read it
  sooner, subtract what you already knew about each user before the experiment."
- **Source:** Deng, Xu, Kohavi and Walker, *Improving the Sensitivity of Online Controlled
  Experiments by Utilizing Pre-Experiment Data*, WSDM 2013; Fabijan et al., *Diagnosing Sample
  Ratio Mismatch in Online Controlled Experiments: A Taxonomy and Rules of Thumb for
  Practitioners*, KDD 2019.

### Postmortem: AWS Kinesis, us-east-1, November 2020

- **Context:** Kinesis Data Streams in us-east-1, used internally by other AWS services, including
  CloudWatch (metrics and logs) and Cognito.
- **Problem:** A capacity addition pushed every Kinesis front-end server over an operating-system
  thread limit (threads per peer), so requests failed until servers were restarted gradually.
  CloudWatch degraded with it, and AWS could not update the Service Health Dashboard at first
  because its posting tool depended on Cognito, also impacted.
- **What they did:** Per AWS's summary: fewer, larger servers (fewer threads), fine-grained alarms
  on thread consumption (a USE saturation signal, section 2), cellularization of the front-end
  fleet, and a status-communication path independent of the affected services.
- **Trade-off / what it cost:** Hours of impact across many services in the region.
- **Lesson for your interviews:** "Your monitoring and your status page must not depend on the
  system they report on; alarm on resource limits (threads, file descriptors) before you hit them."
- **Source:** AWS, *Summary of the Amazon Kinesis Event in the Northern Virginia (US-EAST-1)
  Region*, November 2020.

**Full analysis:** [`case_studies/postmortems.md`, incident 12](../case_studies/postmortems.md#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25): timeline, contributing factors and every fix.

## 18. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Signals | adds metrics and logs to their service | defines RED/USE standards and a shared instrumentation library | defines which questions the org must answer in 5 minutes during an incident, and funds the platform to answer them |
| Percentiles | knows p99 matters | ships histograms with SLO-aligned buckets, never averages quantiles | chooses mergeable sketches fleet-wide; knows when exact counters suffice |
| SLOs | knows the SLO of their service | writes SLOs with product, multiwindow burn-rate alerts | ties error budgets to release policy and planning; SLOs on user journeys across teams |
| Alerting | fixes noisy alerts | symptom-based paging, runbooks, on-call health metrics | treats pages per shift as an org-level health metric; deletes alerts nobody acts on |
| Cost | notices a big bill | sampling and cardinality limits | per-team observability budgets, retention tiers, unit cost per request, build vs buy |
| Incidents | mitigates well | runs incidents as IC, writes good postmortems | turns postmortem themes into roadmap items; measures whether a class of failure disappeared |
| Experiments | reads a p-value off the dashboard | SRM gate, fixed horizon or sequential design, CUPED, delta-method SEs, FDR control, guardrails | decides which launches need an experiment at all, funds the platform, owns the metric definitions and the interference policy |

Principal-level judgement:

- **The question behind the question.** "Design monitoring" really asks: *what will you know,
  how fast, at what cost, and who gets woken up?* Start from user journeys and SLOs, then derive
  signals, then the storage design ([`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md)).
- **Observability is a dependency, so it needs independence.** Meta-monitoring (who watches the
  watcher?), a dead man's switch (an always-firing alert whose *absence* pages), status pages and
  paging paths outside the failure domain they report on (the Kinesis lesson).
- **Cost scales with traffic unless you design otherwise.** Per-request telemetry at 100% grows
  linearly with the business; budget it per request (e.g. "observability is at most a few percent of
  serving cost"), make it visible per team, and use sampling with weights so accuracy survives.
- **Standardize early, migrate slowly.** A shared instrumentation library (OpenTelemetry) with
  standard names and labels is cheap in year one and very expensive in year three, when 400
  services each name latency differently. A vendor-neutral collector tier lets the backend change
  without touching services.
- **SLOs are a social contract.** The math is easy; getting product to accept a launch freeze when
  the budget is gone is the hard part. Agree the policy before the first incident.
- **Blast radius of telemetry.** One label with user ids can take down the shared metrics backend
  for the whole company: enforce cardinality limits per tenant (cells and quotas from
  [`../architecture/`](../architecture/)).
- **Experiments are measurement too.** An SRM gate, a peeking policy, CUPED and FDR control turn
  "it went up after we shipped" into a decision with a known error rate. The principal call is
  where *not* to require one (canaried infrastructure changes, low-traffic products, one-way
  decisions).

## 19. Practical tips, debugging and common interview mistakes

**Debugging recipes.**

- *"p99 doubled, averages look fine."* Check deploy markers first. Then split the latency histogram
  by every label you have (endpoint, region, instance, status): a tail regression usually lives in
  one slice. Then pull exemplar or tail-sampled traces from the slow bucket and read their critical
  paths (section 9). A tail that moves alone often means a queue (GC pauses, a lock, a saturated
  pool, retries), not slower code.
- *"The metrics backend fell over after a deploy."* Cardinality: find the metric whose active-series
  count jumped (most TSDBs expose series per metric name), look for a new label with ids or raw
  paths, drop it at the scraper with a relabel rule, then fix the code.
- *"A counter graph has cliffs."* You are graphing a raw counter or summing before `rate()`.
- *"The alert fired and resolved five times in an hour."* No short window / hysteresis; or the
  `for:` duration is shorter than the noise. Use burn-rate rules (section 12).

**Common interview mistakes.**

1. Averaging percentiles across hosts or time. Say "merge histograms or sketches, then take the
   quantile".
2. Paging on causes (CPU, memory) instead of symptoms (SLO burn).
3. Proposing `user_id` as a metric label. High-cardinality questions belong in events and traces.
4. Designing a metrics system without a word on cardinality, retention, downsampling and the
   cost model.
5. "We'll trace everything at 100%." Do the arithmetic (section 10) and propose head + tail
   sampling.
6. Monitoring that depends on what it monitors; an SLO without a window, a measurement point or a
   budget policy.
7. Logging "everything, searchable forever" with no index model, tiering or PII story; reading an
   A/B test daily until it looks significant; skipping the sample-ratio check.

## 20. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Monitoring vs observability: what is the difference, and what drives the cost of
   each signal?
   <details><summary>Answer</summary>

   Monitoring answers predefined questions (known unknowns) with aggregates: dashboards, alerts.
   Observability lets you ask new questions of existing telemetry (unknown unknowns). Cost
   drivers: metrics scale with **cardinality**, logs and events with **traffic x bytes**, traces
   with **traffic x spans** (hence sampling), profiles with hosts (small).

   **Follow-up:** The CFO asks why observability is 8% of the infrastructure bill. What do you
   cut first? — Rank each signal by cost against the incident questions it actually answered:
   verbose INFO logs (traffic x bytes) and unbounded metric labels usually go first, via dynamic
   sampling and cardinality budgets. Never cut the exact counters behind SLOs and paging.

   </details>

2. [Senior] Counter, gauge, histogram, summary: what is legal on each, and how are counter
   resets handled?
   <details><summary>Answer</summary>

   Counter: `rate()`/`increase()`, never the raw value; gauge: avg/min/max; histogram: sum across
   hosts and time, then estimate quantiles; summary: its quantiles cannot be aggregated (its `_sum`
   and `_count` can). Any decrease means a restart, so the new value is the increase since
   (`increase()`): 718,395 of 721,112 requests vs 252,232 for `last - first`. Always `rate()` before
   `sum()`.

   **Follow-up:** The counter lives in thousands of short-lived serverless invocations. How do
   you get `rate()`? — A scraper never sees processes that die between scrapes. Push deltas to
   an aggregator that keeps a long-lived cumulative counter (StatsD-style, or OTLP delta
   temporality converted to cumulative), then `rate()` the aggregator's series.

   </details>

3. [Senior] Why can you not average p99s across hosts? How do you get the fleet p99?
   <details><summary>Answer</summary>

   A percentile depends on each part's count and shape. Mean of ten host p99s: 487 ms, true p99:
   615 ms, and the error flips sign with the traffic mix. Ship mergeable summaries (identical
   histogram buckets or DDSketch), add them, take the quantile once. Same over time.

   **Follow-up:** 5,000 hosts must report p99 per (endpoint, region) every 10 s. What do you
   ship? — One mergeable histogram or sketch per (host, endpoint, region) per interval, merged
   by key at a regional tier: at a few KB per DDSketch, 5,000 hosts x 50 endpoints is hundreds
   of MB per interval, so merge per region and drop `host` before the global tier.

   </details>

4. [Senior] How does `histogram_quantile` work, what is its error, and how do you bucket a 300
   ms SLO?
   <details><summary>Answer</summary>

   Linear interpolation inside the bucket holding rank $q \cdot n$; error bounded by the bucket
   width (our p99 of 320 ms reads 399 ms with default buckets). Put a boundary exactly at 300 ms:
   the SLI "fraction under 300 ms" becomes an exact ratio of two counters.

   **Follow-up:** Two teams want different thresholds (250 ms and 300 ms) on the same histogram.
   — Add both boundaries (one counter each) or move to exponential/native histograms whose error
   at any threshold is a few percent. Plan boundaries centrally: changing them later breaks
   merges with history.

   </details>

5. [Staff] Derive DDSketch's guarantee. How many buckets for 1 us to 1 h at 1%?
   <details><summary>Answer</summary>

   $\gamma = \frac{1+\alpha}{1-\alpha}$, bucket $\lceil \log_\gamma x \rceil$, estimate
   $\frac{2\gamma^k}{\gamma+1}$: the relative error at both bucket edges is
   $\frac{\gamma-1}{\gamma+1} = \alpha$, for any quantile. Buckets:
   $\ln(3.6 \times 10^9)/\ln\gamma \approx 22/0.02 = 1{,}101$. Merge = add counts, identical to the sketch of the union.

   **Follow-up:** Some values are 0 or negative (clock-skew measurements). What breaks? — There
   is no logarithm for them. Keep a zero bucket for |x| below a tiny threshold and a second
   sketch for -x, as DDSketch implementations do; the relative guarantee then holds on each
   side.

   </details>

6. [Staff] A team wants latency metrics labelled by customer (50,000 customers). Response?
   <details><summary>Answer</summary>

   Series multiply: 14 x 50 services x 20 instances x 30 endpoints x 50,000 = $2 \times 10^{10}$; the
   shared TSDB falls over. Put `customer_id` in sampled wide events and traces; keep a metric only
   for a bounded set (tier, top accounts); enforce cardinality limits at ingestion.

   **Follow-up:** Sales insists the top 50 enterprise customers get per-customer SLO dashboards.
   — A bounded label (`top_customer`, 50 names plus `other`) on the two SLO counters only
   multiplies those by 51, which is affordable; never on every histogram. Enforce it with an
   allowlist at ingestion and send the long tail to events.

   </details>

7. [Staff] Estimate RAM for 26 hours of 10 million series at 10 s, with and without Gorilla.
    <details><summary>Answer</summary>

    $26 \times 3{,}600 / 10 = 9{,}360$ points x $10^7$ series = $9.4 \times 10^{10}$ points: 1.5 TB raw
    (16 B), 128 GB at 1.37 B, plus KBs of index per series (10–40 GB). In-memory becomes feasible.

    **Follow-up:** Most queries now span 30 days. Does it still fit? — 30 days of raw 10-s
    points is ~28x the 26-hour window. Keep only the hot window raw in RAM, serve long ranges
    from 5-minute and 1-hour rollups (30x and 360x fewer points) that store min, max, sum and
    count so every aggregate stays correct.

    </details>

8. [Staff] What is dynamic sampling and why are its counts unbiased?
    <details><summary>Answer</summary>

    A keep rate per key (rare keys and errors at 1, busy keys at count/target); each kept event
    stores its `sample_rate` $r$. It was kept with probability $1/r$ and counts $r$ times, so on
    average it counts once, and the sum of the rates is right on average. Same 5% volume as uniform
    1/20: 213/213 errors kept instead of 7, and the broken customer found (40x lift).

    **Follow-up:** Rates come from the previous window, and a brand-new key floods in. — A new
    key has no count yet, so it is kept at rate 1 until the next window and can blow the budget.
    Add a global ceiling per window (reservoir per key) and recompute rates more often for hot
    keys.

    </details>

9. [Staff] You ingest 10 TB of logs a day. Full-text index or label-only? Do the math.
    <details><summary>Answer</summary>

    Full-text indexes every token (our toy: index = 37% of raw, plus compressed source, on
    replicated SSD); label-only indexes a few stream labels (6 KB for 50,000 lines) and keeps
    compressed chunks in object storage. At 30 days,
    \$0.08/GB-month SSD (2 copies, 70% full) and     \$0.023/GB-month object storage:
    ~\$38,300 vs ~\$1,270 a month for storage. Label-only pays at query time: a needle over one
    service-day greps ~1.7 TB (~1,700 core-seconds at 1 GB/s per core). Good labels plus label-only
    for operational logs; full-text for the small, search-heavy security and audit stream. Scrub PII
    at the agent either way (`scrub` leaked 0 of 106,620, the naive regex 55,206).

    **Follow-up:** Security wants every line searchable by user email for a year. — That is a
    different product with a different blast radius: keep emails out of general logs, and put an
    audit stream keyed by a keyed hash of the user id into a columnar store with its own
    retention and access control. A year of full-text over everything is ~12x the 30-day bill
    and puts PII in the most widely read system.

    </details>

10. [Senior] How does W3C trace context propagate, including through a queue?
    <details><summary>Answer</summary>

    `traceparent: 00-<trace id>-<parent span id>-<flags>`; each service opens a span under the
    incoming parent and sends its own span id on. Invalid headers start a new trace. Through a queue,
    put the context in message headers; the consumer span *links* to the producer span.

    **Follow-up:** A third-party proxy strips unknown headers. — The tree splits at that hop.
    Carry the context in something the proxy forwards (or in the payload metadata), and stitch
    the halves by a request id that both sides log.

    </details>

11. [Staff] How do you compute a trace's critical path and why does it matter?
    <details><summary>Answer</summary>

    Walk back from the root's end, repeatedly picking the child that finished last before the cursor
    and recursing; gaps are the parent's own time. Only critical-path work moves end-to-end latency:
    halving recommendations cut our checkout 34%, halving catalog 0%. Use client-side timings so
    network legs are visible.

    **Follow-up:** Spans come from hosts whose clocks differ by 5 ms. — Raw timestamps can put a
    child before its parent sent the request. Shift each child span to fit inside its parent's
    client span (center it in the send/receive gap) before computing the path, as trace UIs do.

    </details>

12. [Staff] Head vs tail sampling, and why must the decision be propagated?
    <details><summary>Answer</summary>

    Head: cheap, consistent, blind (keeps 10.8% of errors at $p = 0.1$). Tail: buffers whole traces,
    keeps 100% of errors and slow traces at 3.4% of volume, costs collector memory (~1.5 GB for 30 s
    at 50 MB/s) and trace-id routing. Independent coins give complete traces with probability $p^k$
    (0.08% at $p = 0.5$, 10 spans).

    **Follow-up:** The tail-sampling collector crashes and loses its 30-s buffer. — Up to 30 s
    of traces vanish, errors included. Put spans in a durable log keyed by trace id so a
    restarted collector re-reads its window, and keep a small head-sampled baseline as a floor;
    tail sampling must never sit on the request path.

    </details>

13. [Senior] SLI, SLO, SLA, error budget: define them. What is 99.9% over 30 days in minutes?
    <details><summary>Answer</summary>

    SLI: good / valid events, measured near the user. SLO: its target over a window. SLA: a contract
    with penalties, looser than the SLO. Budget: $1 - \text{SLO}$ of events, spent on change.
    99.9% = 43.2 minutes of full outage (or 432 minutes at 10% errors); 99.99% = 4.32 minutes.

    **Follow-up:** Your SLA and your SLO are both 99.9%. What is wrong? — No margin: the first
    SLO breach already owes credits. Set the internal SLO tighter (e.g. 99.95%) so the budget
    policy acts before the contract is breached.

    </details>

14. [Staff] Derive the SRE workbook's burn rates 14.4, 6 and 1.
    <details><summary>Answer</summary>

    Budget consumed $= B \cdot w / \text{period}$, so $B = \text{fraction} \times 720 / w_{\text{hours}}$:
    $0.02 \times 720 / 1 = 14.4$, $0.05 \times 720 / 6 = 6$, $0.10 \times 720 / 72 = 1$. At 99.9%:
    error ratios 1.44%, 0.6%, 0.1%. At 14.4x the budget lasts 50 hours.

    **Follow-up:** The SLO period is 28 days, not 30. Recompute the fast-burn rate. —
    $B = 0.02 \times 672 / 1 = 13.44$. The table is a function of the period and of the budget fraction
    you accept per window: derive it, do not copy it.

    </details>

15. [Staff] How fast does the 1 h 14.4x rule catch a total outage, and why is the budget spent
    at detection constant?
    <details><summary>Answer</summary>

    $t = B(1-\text{SLO})w/e = 14.4 \times 0.001 \times 60 / 1 = 0.86$ min. Budget spent:
    $e t / ((1-\text{SLO}) \cdot \text{period}) = Bw/\text{period} = 14.4/720 = 0.02$, so 2% for any
    $e$ above the threshold: a larger $e$ burns faster but is caught sooner, and the two cancel.
    Below 1.44% it never fires; the 6 h 6x rule covers that.

    **Follow-up:** Traffic is 10x lower at night. Does the outage at 3 a.m. page as fast? — The
    ratio is per request, so with flat traffic inside the window the detection time is the same,
    but each minute burns 10x less budget at night. With very few requests add a minimum-event
    guard so single failures do not page.

    </details>

16. [Staff] After a deploy p99 doubled; p50 and errors are flat. Investigate.
    <details><summary>Answer</summary>

    Confirm with merged histograms; roll back if the SLO burns. Slice by version (canary vs
    baseline), endpoint, region, instance. Read critical paths of slow exemplar or tail-sampled
    traces vs fast ones; check saturation (GC, pools, queues, retries) and a CPU profile diff. A
    tail-only shift usually means queueing or contention.

    **Follow-up:** You rolled back and p99 stayed doubled. — Then the deploy was a coincidence:
    check dependency deploys, the traffic mix (a new client or bot on an expensive endpoint),
    and infrastructure (a degraded host, zone or noisy neighbour); diff exemplar traces from
    before and after to find the span that grew.

    </details>

17. [Staff] Users report errors but dashboards are green. Why?
    <details><summary>Answer</summary>

    The SLI is measured too far from users (DNS, TLS, load balancer, CDN failures never reach server
    metrics), counts the wrong thing (200s with error bodies), averages away a minority (one region
    or app version), or the pipeline is stale. Fix: edge or client SLIs, probes, per-segment SLOs,
    meta-monitoring.

    **Follow-up:** How do you measure what clients see without trusting clients? — Combine
    sampled real-user beacons (aggregated, bot-filtered), synthetic probes from several
    networks, and load-balancer logs; where they disagree is where the failure sits.

    </details>

18. [Senior] A low-traffic service (10 requests an hour at night) pages on single failures. What do you
    do?
    <details><summary>Answer</summary>

    One failure in 10 requests is 10% errors, 100x burn. Require a minimum event count, add
    synthetic probes, group small services into one SLO, use longer windows, or use a time-based
    ("bad minutes") SLO.

    **Follow-up:** The service gets 50 requests a day. — Ratios are meaningless. Make synthetic
    probes the denominator (one per minute), alert on several consecutive failures or on a 'bad
    minutes' SLO over a long window, and ticket rather than page.

    </details>

19. [Staff] You are incident commander for a SEV1. First 15 minutes?
    <details><summary>Answer</summary>

    Declare severity, one channel, assign ops lead (sole hands on production), comms lead and scribe.
    Ask what changed; push mitigation first (rollback, flag off, drain the cell, shed load); set the
    next update time. Do not debug yourself.

    **Follow-up:** Two senior engineers disagree mid-incident: roll back or fix forward? — The
    IC decides with a bias to mitigation: roll back if the change is a plausible cause and
    rollback is safe (no irreversible migration); fix forward only when rollback is riskier.
    Timebox it and log the decision.

    </details>

20. [Senior] What is a sample-ratio mismatch, how do you test for it, and what do you do when it
    fires?
    <details><summary>Answer</summary>

    Observed arm sizes that do not match the configured split. Chi-square goodness of fit (1 degree
    of freedom for two arms) before anyone reads results, with a strict threshold (p < 0.001). Our
    no-op treatment that lost 2% of users before logging: 199,961 vs 196,046, $\chi^2 = 38.7$, p =
    4.9e-10, while the naive readout said +1.44% (p = 1.6e-6). When it fires, do not read or
    reweight: find the cause (bots, crashes or redirects before the exposure log, asymmetric
    triggering), fix, rerun. Fabijan et al. found SRMs in about 6% of Microsoft's experiments.

    **Follow-up:** The SRM shows only on day 1. — Suspect the rollout itself: config reaching
    some servers before others, or cached pages serving one arm's content. Fix and restart
    rather than dropping day 1: users who arrive on day 1 differ from later ones, so trimming
    them can bias the result.

    </details>

21. [Staff] Why does checking an A/B test every day inflate false positives, and what do you do
    instead?
    <details><summary>Answer</summary>

    Each look is another chance for noise to cross 1.96; looks are correlated but not identical, so
    the chances add up: 8.3% at 2 looks, 14.2% at 5, 24.8% at 20 (exact, grid recursion; 25.5% in
    4,000 simulated A/A tests). Options: a fixed horizon from a power calculation
    ($n \approx 16\sigma^2/\delta^2$ per arm), group-sequential boundaries (Pocock: 2.413 at each of 5 looks;
    O'Brien-Fleming: 4.56 down to 2.04), or always-valid p-values (mSPRT) when people will watch
    continuously.

    **Follow-up:** Product insists on a live dashboard. — Show always-valid confidence
    intervals, or show the decision only at the planned group-sequential looks. Either costs
    some power (or a larger maximum sample), which is the honest price of looking.

    </details>

22. [Staff] Explain CUPED. When does it fail?
    <details><summary>Answer</summary>

    Replace $Y$ by $Y - \theta(X - \bar{X})$ with $X$ the same metric before the experiment and
    $\theta = \mathrm{cov}(X,Y)/\mathrm{var}(X)$ pooled over arms. Unbiased because $X$
    predates assignment; the variance falls to $1 - \rho^2$ of its old value (measured 0.50 vs 0.51 at $\rho = 0.7$), so
    201 users per arm give the power of 393. Bing reported ~50% on queries per user, under 5% on
    revenue per user. It fails with low correlation, for users without history, and catastrophically
    with a covariate the treatment moves (estimate 0.300 → −0.008).

    **Follow-up:** Half the users are new and have no pre-period data. — They get no reduction,
    so the total gain roughly halves. Use other pre-assignment covariates (platform, country,
    acquisition channel) or a model's prediction built only from pre-assignment data (regression
    adjustment); never post-assignment data.

    </details>

23. [Staff] Design alerting for a new API with 99.9% availability and 300 ms p99 SLOs.
    <details><summary>Answer</summary>

    SLIs at the load balancer (non-5xx ratio; fraction under 300 ms with a bucket boundary there).
    Pages: 1 h/5 min 14.4x and 6 h/30 min 6x per SLI; tickets at 3 d/6 h 1x; minimum-traffic guard.
    Causes (saturation, cert expiry) as tickets and dashboards. Runbooks, owner routing, a written
    budget policy, a weekly page review, meta-monitoring with a dead man's switch.

    **Follow-up:** The API depends on a service with a 99.5% SLO. — Without a fallback you
    cannot beat 99.5%. Degrade gracefully (cache, defaults) so the dependency's failures do not
    reach users, renegotiate its SLO, or set yours honestly; page on your users' SLO and route
    the dependency's burn to its owners.

    </details>

24. [Principal] The observability bill grew 3x while traffic grew 1.5x. Plan?
    <details><summary>Answer</summary>

    Make cost visible per team and signal. Usual causes: cardinality and logs. Levers: cardinality
    budgets at ingestion, drop per-instance labels after aggregation, weighted dynamic and tail
    sampling, tiered retention, events instead of log spam. Track cost per million requests; keep a
    vendor-neutral collector so build-vs-buy stays open.

    **Follow-up:** Teams refuse sampling: 'we need every log line to debug'. — Show that dynamic
    sampling keeps every error and rare key (213 of 213 errors at 5% of the volume), offer a
    force-keep header for debugging sessions, and charge cost back per team so the trade-off is
    theirs to make.

    </details>

25. [Principal] Who monitors the monitoring, and how do you keep it independent?
    <details><summary>Answer</summary>

    A minimal separate stack watching ingestion lag, rule evaluation and alert delivery; a dead
    man's switch (an always-firing alert whose absence pages); paging and status pages outside the
    failure domain (AWS Kinesis 2020: CloudWatch impaired, status tool depended on Cognito). The
    alert path must work with its dependencies down.

    **Follow-up:** Your external dead man's switch provider has an outage. — You get a false
    page from the missing heartbeat: the safe failure. Use two independent paths and dedupe; the
    failure you must design out is silence.

    </details>

26. [Principal] A marketplace team wants to A/B test a new surge-pricing algorithm by
    randomizing riders. What goes wrong, and how do you design the test?
    <details><summary>Answer</summary>

    Riders compete for one driver pool: if treatment prices push some riders away, control riders
    get faster pickups, so the comparison measures a transfer between arms, not the effect of
    rolling the algorithm out to everyone. Randomize where the interference lives: switchbacks
    (region x 30-minute windows, alternating policy, analysed on region-time units as DoorDash
    described), or regions as clusters. Add burn-in to absorb carryover between windows, compute
    power from the number of units (not riders), and keep rider-level guardrails such as
    cancellation rate.

    **Follow-up:** Switchbacks give too few units to see a 1% effect. — Add units (shorter
    windows, more regions, a longer test), reduce variance with CUPED on each region's
    pre-period metrics, accept a larger detectable effect, or pre-screen candidates by offline
    replay or simulation and switchback only the finalists.

    </details>

27. [Principal] Leadership wants every launch gated by an A/B test. What do you build, and what
    do you not gate?
    <details><summary>Answer</summary>

    Build: an assignment service with salts and layers, exposure logging at the point of divergence,
    a governed metric layer with one OEC per product, an automatic SRM gate, fixed-horizon or
    sequential readouts, CUPED, guardrails tied to SLOs that can stop a ramp, and an experiment
    review. Do not gate: infrastructure changes (canary plus SLO burn), bug and security fixes,
    legal changes, products without the traffic to reach power. Price it: an experiment occupies
    traffic for weeks, so the queue of ideas competes for users; prioritize.

    **Follow-up:** A year later teams slice by country until something is significant. —
    Pre-register the OEC and its analysis, show segment results only under false-discovery-rate
    control (Benjamini-Hochberg, section 16), require a rerun to confirm surprising wins, and keep
    a long-term holdout to check that the sum of the shipped wins really happened.

    </details>

## 21. Exercises

1. **Break it (DDSketch).** In `DDSketch::value` (`sketches.hpp`), return `std::pow(gamma, k)` (the
   bucket's upper edge) instead of `2 * std::pow(gamma, k) / (gamma + 1)`. Predict the worst relative
   error and which checks fail, then run `./run observability/observability_check`. Restore it and
   change `std::ceil` to `std::round` in `key()`: which checks fail now, and why?
   <details><summary>Observed</summary>

   Upper edge: section 2's first check fails with a worst error of 2.099 x alpha (the estimate sits
   at the far end of the bucket, about $2\alpha$ away), and the collapsing check fails too.
   `std::round`: worst 1.973 x alpha, same two failures: `value()` assumes bucket $k$ covers
   $(\gamma^{k-1}, \gamma^k]$ while `std::round` files values from
   $(\gamma^{k-1/2}, \gamma^{k+1/2}]$.

   </details>

2. **Break it (counter resets).** In `increase()` (`metrics.hpp`), let the loop add `cur - prev` every
   time. Which check fails, and by how much? Why can no query recover the truth if only the first and
   last samples are kept?
   <details><summary>Observed</summary>

   Section 4's first check fails: worst error 93.83% over the random restart scenarios. Each
   restart throws away everything counted before it; with only two samples you cannot know how
   many resets happened or what the counter reached before each one.

   </details>

3. **Break it (alerts and traces).** (a) In `evaluate()` (`slo.hpp`), drop the short-window condition
   and predict how long the multiwindow rule keeps paging after the fix. (b) Change the default of
   `client_spans` in `ExecuteOptions` (`tracing.hpp`) to `false`: how many of the 150 random trees get
   a wrong critical path? Find one and explain which network leg the server spans cannot see.
   <details><summary>Observed</summary>

   (a) The reset check fails: 3 minutes becomes 42. (b) The critical-path span check fails on 1 of
   150 trees: server spans omit the response's trip back, so a branch that finished slightly later
   on the client side looks shorter.

   </details>

4. **Break it (experiments).** (a) Make `unit_hash()` (`experiments.hpp`) ignore `salt` (hash only the
   unit). (b) In `crossing_probability()`, set `limit` to `bounds[k]` (forget that the running sum's
   boundary grows with $\sqrt{k}$). Predict which section-9 checks fail and the numbers they print.
   <details><summary>Observed</summary>

   (a) Two failures: every experiment now splits users identically, so the 120 SRM p-values are
   one value repeated (KS distance 0.502 vs a 0.149 critical value), and assignments across
   "different" experiments are perfectly correlated (p = 0.00). (b) Three failures: 2 looks give
   0.184 instead of 0.083, the recursion no longer matches the simulation (0.973 vs 0.255 at 20
   looks), and the K=5 constants (Pocock and O'Brien-Fleming) hit the bisection's upper bracket
   at 3.000, while Pocock K=2 lands at 2.796 instead of 2.178.

   </details>

5. **t-digest.** Implement a merging t-digest (scale function $k_1$) in `sketches.hpp`, add it to
   `fig_sketch_error_vs_memory`, and add a check that its p99 error is under 1% on the lognormal
   data at 100 centroids. Is it mergeable bucket-for-bucket like DDSketch? Show it is not. Success
   criteria: p99 and p99.9 within 1% relative error at compression 100 (≤ ~100 centroids); merging
   two digests gives quantiles within 1% of a digest of the union but **different centroids** (print
   one), while DDSketch's merge is exact bucket for bucket.
6. **Bootstrap the delta method.** Add `bootstrap_ratio_se(clicks, views, resamples, rng)` that
   resamples *users* with replacement, and a check on 20 arms of `ratio_aa_experiments()`.
   Success criteria: user-level bootstrap SE (1,000 resamples) within ±10% of
   `delta_method_ratio()`'s (≈ 0.0090 at 1,000 users per arm); a *page-view*-level bootstrap
   reproduces the naive 0.0059 (negative control); CPU-time ratio ≈ the number of resamples.
7. **Exemplars.** Attach the trace id of one observation per histogram bucket (as OpenMetrics
   exemplars do) in `Histogram` (`metrics.hpp`), emit them in `render()`, and check that every
   exemplar's value lies in its bucket. Success criteria: 0 out-of-bucket exemplars over 10,000
   observations, at most one per bucket per scrape, and the "exposition: cumulative buckets monotone
   ..." line still passes.
8. **Downsampling.** Write `rollup(points, step)` that turns 10-s points into 5-minute (min, max,
   sum, count) tuples, encode each field with `encode()` of `gorilla.hpp`, and check that `rate()`
   over rollups equals `rate()` over raw data and that averages computed from sum/count are exact.
   Why must you never store only the average? Success criteria: rates and sum/count averages equal
   raw to 1e-9 on the realistic series; 7.5x fewer values (4 fields per 5 minutes vs 30 points;
   report the measured bits); an average of averages over uneven counts is off by a printed,
   non-zero amount.
9. **A tail-sampling collector.** Spans of a trace arrive out of order over up to 2 s. Write a
   collector with a bounded buffer and a decision timeout; measure memory vs timeout and the
   fraction of traces decided before their last span arrived; check that a timeout above the
   maximum span delay leaves no trace incomplete.
   Success criteria: buffered traces ≈ rate × timeout (Little's law: 1,000/s × 2.5 s ≈ 2,500);
   with 10 spans per trace, delays uniform on [0, 2] s and the timer started at the first span, a
   1-s timeout leaves ~99% incomplete ($1 - (10 \cdot 0.5^9 - 9 \cdot 0.5^{10}) \approx 0.989$),
   any timeout ≥ 2 s leaves 0.
10. **Design (metrics platform).** Write a one-page design doc, using the templates in
    [`../principal/`](../principal/), for a metrics platform ingesting 50 million active series at
    a 10-s interval with 13 months of retention. Include the ingestion path, the TSDB layout
    (section 7), downsampling, cardinality limits, query fan-out, meta-monitoring and a cost
    estimate. Compare with [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md).
    Success criteria:
    - Ingest rate and hot storage computed step by step. Reference: 50 M series / 10 s = 5 M
      samples/s; at Gorilla's 1.37 B/point that is 592 GB/day; 30 days raw (17.8 TB) plus 12
      months of 5-minute rollups at 7.5x fewer values (~29 TB) ≈ **47 TB** before replication.
      Land within ±50% for the same assumptions.
    - States \$/month for storage and compute, with the arithmetic and the price assumptions.
    - Names the replication vs HA-pair trade-off and picks one with a reason.
    - Bounds the blast radius of one tenant's cardinality explosion (per-tenant limits, cells).
    - Meta-monitoring and paging work with the platform down.
    - Scores >= 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
11. **Design (SLOs for LLM serving).** Define SLIs and SLOs (time to first token, time per output
    token, error ratio) and the alerting for an LLM inference platform
    ([`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md)). Which
    signals need high cardinality (model version, tenant) and where do they go?
    Success criteria:
    - Each SLI names its measurement point and its good/valid definition.
    - Burn-rate rules derived from your SLO period (not copied), with detection times. Reference for
      99.9% over 30 days: the 14.4x / 1-hour rule pages after $14.4 \times 0.001 \times 60 / e$
      minutes, 0.86 min at an error ratio $e$ of 100% and 8.6 min at 10% (section 12).
    - High-cardinality fields routed to events or traces, with the series count you avoided
      (e.g. 50 model versions × 2,000 tenants × 20 latency buckets = 2 M series per metric).
    - A low-traffic tenant policy (minimum events or probes).
    - Rollback trigger for a bad model version tied to the SLO burn.
12. **Design (experimentation platform).** A one-page design for an experimentation platform for
    a product with 20 million daily users running 200 concurrent experiments; compare with
    [`../interviews/30-experimentation-platform.md`](../interviews/30-experimentation-platform.md).
    Success criteria:
    - Assignment (salts, layers) and exposure logging at the point of divergence, in both arms.
    - SRM gate with a threshold and the smallest loss it detects at your sample sizes
      ($\ell \approx \sqrt{43/N}$).
    - A peeking policy with numbers (fixed horizon, or named sequential boundaries).
    - Sample size for one real metric from $16\sigma^2/\delta^2$ (reference: 5% conversion, 2%
      relative lift → 760,000 users per arm, section 16), the CUPED gain from a stated $\rho$, and
      the BH rule for the secondary metrics.
    - Guardrails tied to SLOs, an interference policy (when to cluster or switchback), and
      \$/month for the event pipeline with the arithmetic.

## 22. Resources

- Sigelman et al., *Dapper, a Large-Scale Distributed Systems Tracing Infrastructure*, Google
  Technical Report (2010).
- Pelkonen et al., *Gorilla: A Fast, Scalable, In-Memory Time Series Database*, VLDB (2015).
- Masson, Rim, Lee, *DDSketch: A Fast and Fully-Mergeable Quantile Sketch with Relative-Error
  Guarantees*, VLDB (2019): [arXiv:1908.10693](https://arxiv.org/abs/1908.10693).
- Dunning, Ertl, *Computing Extremely Accurate Quantiles Using t-Digests* (2019):
  [arXiv:1902.04023](https://arxiv.org/abs/1902.04023).
- Beyer, Jones, Petoff, Murphy (eds.), *Site Reliability Engineering*, O'Reilly (2016): chapters
  "Monitoring Distributed Systems", "Being On-Call", "Managing Incidents", "Postmortem Culture";
  free at [sre.google/books](https://sre.google/books/).
- Beyer et al. (eds.), *The Site Reliability Workbook*, O'Reilly (2018): "Implementing SLOs" and
  "Alerting on SLOs"; free at [sre.google/books](https://sre.google/books/).
- Majors, Fong-Jones, Miranda, *Observability Engineering*, O'Reilly (2022).
- Sridharan, *Distributed Systems Observability*, O'Reilly (2018).
- Abraham et al., *Scuba: Diving into Data at Facebook*, VLDB (2013).
- Adams et al., *Monarch: Google's Planet-Scale In-Memory Time Series Database*, VLDB (2020).
- Ren et al., *Google-Wide Profiling: A Continuous Profiling Infrastructure for Data Centers*,
  IEEE Micro (2010).
- Dean, Barroso, *The Tail at Scale*, CACM (2013).
- W3C, *Trace Context* Recommendation: [w3.org/TR/trace-context](https://www.w3.org/TR/trace-context/).
- AWS, *Summary of the Amazon Kinesis Event in the Northern Virginia (US-EAST-1) Region* (Nov
  2020): [aws.amazon.com/message/11201](https://aws.amazon.com/message/11201/).
- Brendan Gregg, *The USE Method* and *Flame Graphs*; Gil Tene, *How NOT to Measure Latency*.
- Kohavi, Tang, Xu, *Trustworthy Online Controlled Experiments: A Practical Guide to A/B
  Testing*, Cambridge University Press (2020).
- Deng, Xu, Kohavi, Walker, *Improving the Sensitivity of Online Controlled Experiments by
  Utilizing Pre-Experiment Data* (CUPED), WSDM (2013).
- Fabijan et al., *Diagnosing Sample Ratio Mismatch in Online Controlled Experiments: A Taxonomy
  and Rules of Thumb for Practitioners*, KDD (2019).
- Tang, Agarwal, O'Brien, Meyer, *Overlapping Experiment Infrastructure: More, Better, Faster
  Experimentation*, KDD (2010).
- Johari, Koomen, Pekelis, Walsh, *Peeking at A/B Tests: Why It Matters, and What to Do About
  It*, KDD (2017).
- Armitage, McPherson, Rowe, *Repeated Significance Tests on Accumulating Data*, JRSS A (1969);
  Pocock, *Group Sequential Methods in the Design and Analysis of Clinical Trials*, Biometrika
  (1977); O'Brien, Fleming, *A Multiple Testing Procedure for Clinical Trials*, Biometrics (1979).
- DoorDash Engineering, *Switchback Tests and Randomized Experimentation Under Network Effects at
  DoorDash* (2018).
- Deng, Knoblich, Lu, *Applying the Delta Method in Metric Analytics: A Practical Guide with Novel
  Ideas*, KDD (2018); Benjamini, Hochberg, *Controlling the False Discovery Rate: A Practical and
  Powerful Approach to Multiple Testing*, JRSS B (1995).
- Grafana Labs, *Loki documentation*: labels, streams and chunks
  ([grafana.com/docs/loki](https://grafana.com/docs/loki/latest/)).
