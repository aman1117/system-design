# Observability: see inside a running system, and know when to wake someone up

A system you cannot see into is a system you cannot operate. This folder builds modern
observability from scratch: metric types with counter-reset handling and the Prometheus
exposition format; four ways to compute a percentile (exact, fixed buckets, HDR histogram,
DDSketch with its relative-error guarantee and exact merge); Facebook's Gorilla time-series
compression at the bit level; distributed tracing with W3C `traceparent` propagation,
critical-path analysis and head vs tail sampling; wide events with dynamic sampling; and SLO
error budgets with the Google SRE workbook's multiwindow, multi-burn-rate alerts evaluated on
simulated months of traffic. No Prometheus, no OpenTelemetry SDK: you see every line, and
`observability_check.py` proves every claim.

> **Prerequisite:** [`../estimation/`](../estimation/) (percentiles, tail latency, Little's law),
> [`../reliability/`](../reliability/) (the failures your alerts will report). Helpful:
> [`../storage_engines/`](../storage_engines/) (section 7 is a storage engine for time series),
> [`../probabilistic/`](../probabilistic/) (section 5's sketches are cousins of HyperLogLog).
>
> **Used by:** [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md)
> (this module is its engine room), [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md),
> and section 10 ("Observability and SLOs") of every interview design.

## Files

| File | What it teaches |
|------|-----------------|
| `metrics.py` | `Counter`, `Gauge`, `Histogram`, a `Registry` rendering the **Prometheus text format**; `increase()` with **counter-reset detection** vs naive `last - first`; a scraper with restarts; `series_count()` and `cardinality_ladder()`. |
| `sketches.py` | `exact_quantile()` (the reference), `FixedBucketHistogram` (`le` buckets + `histogram_quantile()`), `HDRHistogram` (error $\le 2^{-(p+1)}$), `DDSketch` (relative error $\le \alpha$, exact merge, collapsing), `average_of_quantiles()` (the classic mistake), a fleet with a degraded host. |
| `gorilla.py` | `BitWriter`/`BitReader`; **delta-of-delta** timestamps and **XOR** floats (`encode`/`decode`, bit-exact incl. NaN payloads and `-0.0`); `realistic_series()` and per-code-path statistics. |
| `tracing.py` | `format_traceparent`/`parse_traceparent` (W3C rules); call graphs instantiated into requests; `execute()` where **only the header crosses the network**; `critical_path()` from timestamps vs `longest_path_bruteforce()`; `head_sample`, `tail_sample`, `independent_sample` (the broken one). |
| `slo.py` | Error budgets, `burn_rate_for()`, `detection_time_formula()`; 30-day minute-level timelines with diurnal traffic, deploy blips and incidents; `AlertRule` + `evaluate()` (prefix-sum windows); `score()`/`compare_strategies()`: precision, recall, detection and reset time. |
| `events.py` | Wide events with high-cardinality fields; uniform vs **dynamic sampling** with `sample_rate` weights; `find_needle()` (which field value is over-represented among errors). |
| `observability_check.py` | 31 checks in ~3 s: sketches vs exact quantiles, merges vs unions, Gorilla round trips, counter resets, traceparent rules, critical path vs brute force, sampling capture rates, the SRE workbook table, detection times vs the formula, plus negative controls. |
| `trace_visual.py` | One checkout request step by step: spans opening and closing with the `traceparent` each received, a Gantt chart with the critical path, and a "what if this call were 2x faster" replay. |
| `make_figures.py` → `images/` | The 9 figures below, from the module's own code (~25 s). |

### Suggested order

1. Read sections 1–3, then run `python observability/metrics.py` (~0.2 s): the exposition format
   and the counter-reset numbers.
2. Read sections 4–5 and run `python observability/sketches.py` (~1 s).
3. Read sections 6–7 and run `python observability/gorilla.py` (~0.3 s) with the code table of
   section 7 next to `encode()`.
4. Read section 8 and run `python observability/events.py` (~2 s).
5. Run `python observability/trace_visual.py` (Enter between steps; ~1 s with `--no-pause`), read
   sections 9–10, run `python observability/tracing.py` (~5 s, 20,000 traces).
6. Run `python observability/observability_check.py`: everything so far, checked in ~3 s.
7. Read sections 11–12 with `python observability/slo.py` (~3 s) open.
8. Read sections 13–17, then answer the interview questions out loud and do the exercises.

Redraw the pictures with `python observability/make_figures.py` (needs matplotlib and numpy).
Run every script from the repo root; everything is seeded and standard-library only.

---

## 1. Monitoring vs observability, and the signals

**The problem.** At 03:12 the checkout error rate goes from 0.02% to 2%. You must answer, in
order: *is it real?*, *how bad?*, *where?* (service, region, build, customer) and *why?*. The first
two are **monitoring**: predefined questions over aggregates, answered by dashboards and alerts
(known unknowns). The last two need **observability**: asking *new* questions of the telemetry the
system already emits, without shipping code (unknown unknowns). The term comes from control theory
and was popularized in software around 2016–2018 by Charity Majors and colleagues at Honeycomb and
by Cindy Sridharan's *Distributed Systems Observability*. You need both.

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
load and knows when a target is down (`up == 0`). *Push* (StatsD, OTLP) suits short-lived jobs,
NAT and event data, but the backend must absorb floods. **Where to aggregate** decides the bill:
in-process aggregation costs O(series), shipping raw events costs O(traffic) (section 15).

## 2. What to measure: golden signals, RED and USE

| Method | For | Signals | Origin |
|---|---|---|---|
| **Four golden signals** | user-facing systems | latency (successes and failures separately), traffic, errors (incl. 200s with wrong content), saturation | Google SRE book (2016) |
| **RED** | every request-driven service | **R**ate, **E**rrors, **D**uration (a histogram) | Tom Wilkie (~2015) |
| **USE** | every resource (CPU, disk, pools) | **U**tilization, **S**aturation (queued work), **E**rrors | Brendan Gregg (~2012) |

RED says *users* are hurting; USE says *which resource* is the bottleneck. Three subtleties:
**separate the latency of errors** (a 2 ms 503 *improves* average latency during an outage);
**saturation predicts, utilization lags** (a growing queue is the earliest warning, by Little's law
from [`../estimation/`](../estimation/)); and **measure at the edge** (server metrics miss requests
that died at DNS, TLS or the load balancer). Page on **symptoms** users feel (SLO burn), use
**causes** (CPU, replica lag) for dashboards and tickets (section 13).

## 3. Metric types and the math they allow

**The problem.** A dashboard says the service handled 252,232 requests in two hours; it handled
721,112. The counter reset on three restarts and the query subtracted the first sample from the last.

| Type | Semantics | Legal | Illegal |
|---|---|---|---|
| **Counter** | monotonic total, resets to 0 on restart | `rate()`, `increase()`; sum across instances *after* rate | graphing raw values; `last - first` |
| **Gauge** | current value (queue depth, memory) | avg/min/max over time and instances | `rate()` |
| **Histogram** | a counter per `le` bucket + `_sum` + `_count` | add across instances, subtract across time, *then* estimate quantiles | averaging quantiles |
| **Summary** | quantiles computed in-process | read one instance's p99 | **any** aggregation |

`metrics.py` renders what `GET /metrics` returns (buckets are **cumulative**, so `+Inf` equals
`_count`; the check verifies it on the rendered text):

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
since then (`metrics.increase`):

```python
for (_, prev), (_, cur) in zip(samples, samples[1:]):
    total += cur - prev if cur >= prev else cur
```

On a process at ~100 req/s scraped every 15 s for 2 hours with three restarts: true 721,112;
`increase()` 718,395 (−0.377%, the requests served between the last scrape and each crash die with
the process); naive `last - first` 252,232 (−65.0%). PromQL's `rate()` does the same plus an
extrapolation to the window edges. Two rules follow: `rate()` **before** `sum()` (summing raw
counters hides one instance's reset in another's growth), and make the `rate()` window cover several
scrapes (about 4x the interval is a common rule of thumb).

## 4. Percentiles, and why you cannot average them

**The problem.** Ten hosts report their p99s; a dashboard averages them and shows 487 ms. Users
experience 615 ms. Nobody notices, because the number looks plausible.

Percentiles matter because the tail is what users remember (a page fanning out to 100 backends
with a 1% slow rate sees at least one slow call $1 - 0.99^{100} = 63\%$ of the time; "The Tail at
Scale" in [`../estimation/`](../estimation/)). But a percentile is an **order statistic** of a
specific set, and order statistics do not compose:

```math
\text{p99}(A \cup B) \ne \frac{\text{p99}(A) + \text{p99}(B)}{2},
\qquad
\text{p99}(\text{day}) \ne \text{mean of the 1{,}440 per-minute p99s}
```

![Averaging per-host p99s](images/averaged_percentiles.png)

**What to look at:** left, `sketches.fleet_latencies()`: nine healthy hosts (2,000 requests,
p99 ~300 ms) and a degraded h0 (600 requests, p99 ~2 s). Mean of the ten p99s **487 ms**; true
p99 of all 18,600 requests **615 ms**; ten merged DDSketches (section 5) **613 ms**. Right, as h0's
traffic share changes, the averaged number is *too high* when h0 serves little (376 vs 333 ms at
2%: it weighs 10% in the mean but holds few requests) and *too low* when it serves a lot (485 vs
1,223 ms at 2x). Not even a bias you could correct.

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

**Fixed buckets (Prometheus).** Count into buckets with fixed bounds (the Go client's
`DefBuckets`: `.005, .01, .025, .05, .1, .25, .5, 1, 2.5, 5, 10` s; the Python client adds `.075`,
`.75` and `7.5`). `histogram_quantile()` finds the bucket holding rank
$q \cdot n$ and interpolates linearly (`FixedBucketHistogram.quantile`):
`lower + (upper - lower) * (rank - below) / in_bucket`. The error is bounded by **your bucket
width**, not by a percentage. On 100,000 lognormal latencies (median 50 ms):

| quantile | exact | Prometheus default (12 buckets) | HDR, $p = 7$ | DDSketch, $\alpha = 1\%$ |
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
`HDRHistogram._index` keeps the top $p+1$ bits of the value, so each bucket's width over its lower
edge is at most $2^{-p}$ and the midpoint is within $2^{-(p+1)}$ (0.39% at $p = 7$; the check
measures at most 0.754 of the bound). Fast integer-only recording, but it preallocates the whole
range (3,287 buckets for 1 us to 1 h).

**DDSketch** (Masson, Rim, Lee, VLDB 2019) is the cleanest log-bucket design:

```math
\gamma = \frac{1+\alpha}{1-\alpha}, \qquad
\text{bucket}(x) = \lceil \log_\gamma x \rceil \text{ covers } (\gamma^{k-1}, \gamma^{k}], \qquad
\hat{x}_k = \frac{2\gamma^{k}}{\gamma + 1}
```

At the two edges of bucket $k$ the relative errors are
$\frac{\hat{x}_k - \gamma^{k-1}}{\gamma^{k-1}} = \frac{2\gamma}{\gamma+1} - 1$ and
$\frac{\gamma^{k} - \hat{x}_k}{\gamma^{k}} = 1 - \frac{2}{\gamma+1}$, both equal to
$\frac{\gamma-1}{\gamma+1} = \alpha$. The true quantile (rank $\lfloor q(n-1) \rfloor$) lies in the
bucket where the cumulative count crosses the rank, so the answer is within $\alpha$ **for every
quantile and every distribution**: the check measures a worst case of exactly 1.000 x $\alpha$ over
165 quantiles (the bound is tight). **Size**: $\log_\gamma(x_{\max}/x_{\min})$ buckets; at 1%,
$\ln\gamma \approx 0.02$, so 1 us to 1 hour needs **1,101** buckets (real data touched 307), a few
KB. **Merge** = add counts per bucket: identical to the sketch of the union (checked on 20 random
merges in random order). **Bounded memory**: `_maybe_collapse` merges the *lowest* buckets past a
cap; capped from 276 to 120 buckets, p75–p99.9 stay within 1% while p1 becomes 803% off, the right
trade for latency.

![Sketch error vs memory](images/sketch_error_vs_memory.png)

**What to look at:** worst relative error over p50–p99.9 vs buckets. The red star is the Prometheus
default: 25–30% error. *Linear* buckets (orange) are hopeless on the heavy Pareto tail. Exponential
buckets, HDR and DDSketch fall on roughly one line, ~1% at 100–200 buckets, because they are all
**log-spaced**. That is the honest conclusion: the magic is log spacing; what DDSketch adds is a
guarantee without knowing the range in advance, sparse storage and exact merges with a memory cap.
Prometheus native histograms and OpenTelemetry's exponential histogram (base
$2^{2^{-\text{scale}}}$) use the same idea.

| Option | Pros | Cons | Use when |
|---|---|---|---|
| Summary (client quantiles) | cheap to read | **not aggregatable** | one process, never aggregated |
| Fixed buckets | exact merge and exact threshold fractions | error = bucket width | SLO thresholds known |
| HDR histogram | fast, relative error $2^{-(p+1)}$, mergeable | preallocates its range | in-process recording, load testers |
| DDSketch | relative error $\le \alpha$ everywhere, exact merge, collapsible | a log per insert | fleet-wide percentiles |
| t-digest | very accurate at the extremes, compact | no hard relative bound, approximate merge | analytics engines |
| KLL / GK | provable rank error $\epsilon n$ | rank error is the wrong metric for long tails | approximate SQL percentiles |

**When not to use a sketch:** if the only question is "what fraction met 300 ms", two counters are
exact and cheaper.

## 6. Cardinality: the bill nobody sees coming

**The problem.** An engineer adds `user_id` as a label "to debug one customer". Two hours later
the metrics backend runs out of memory and alerting goes dark for the whole company.

Every distinct combination of label values is a separate **time series** with its own in-memory
chunk, index postings and storage, and the count is a **product**:
$\text{series} = (\text{series per label set}) \times \prod_{\ell} |\text{values}(\ell)|$.

![Cardinality explosion](images/cardinality.png)

**What to look at:** one HTTP latency histogram (11 buckets + `+Inf` + `_sum` + `_count` = 14 series
per label set) as labels are added (`metrics.cardinality_ladder`). Service (50), instance (20),
endpoint (30) and status (8) already give 3,360,000 series; region and tier 80,640,000; a
1,000-value `user_id` multiplies that to 80.6 **billion**. Memory assumes ~4 KiB per active series
(an order-of-magnitude assumption for an in-memory head with index; systems differ). The product is
an upper bound (only combinations that occur create series), but high-cardinality labels do
co-occur with everything.

Controls: never put unbounded values in labels (ids, raw URLs, error messages; normalize to route
templates and enums); per-team series budgets enforced at ingestion (Prometheus' per-scrape
`sample_limit`, vendor quotas); drop `instance` after aggregating with recording rules; move "which
customer" questions to events and traces (section 8). Hosted metrics are commonly billed per active
series: at an **assumed** \$0.05 per series-month, 3.36 million series cost \$168,000 a month, and
dropping `instance` (20x fewer) saves \$160,000.

## 7. Storing time series: Gorilla compression

**The problem.** 10 million series sampled every 10 s at 16 bytes per (timestamp, float64) is
$10^7 \times 8{,}640 \times 16 = 1.4$ TB a day, mostly queried in the last hours by dashboards and
alerts that need millisecond answers. You want recent data in RAM. Facebook's Gorilla (VLDB 2015)
made that possible by compressing points to ~1.37 bytes on average.

**Timestamps: delta-of-delta.** With a fixed scrape interval
$D = (t_n - t_{n-1}) - (t_{n-1} - t_{n-2})$ is almost always 0 (`gorilla._write_dod`):

| $D$ (s) | 0 | $[-63, 64]$ | $[-255, 256]$ | $[-2047, 2048]$ | else |
|---|---|---|---|---|---|
| bits | `0` | `10` + 7 | `110` + 9 | `1110` + 12 | `1111` + 32 |

**Values: XOR with the previous value.** Consecutive floats share sign, exponent and high mantissa
bits, so the XOR is zero or a short run of meaningful bits:

```python
x = bits ^ prev_bits
if x == 0:
    w.write(0, 1)                                    # same value: 1 bit
elif prev_lead >= 0 and lead >= prev_lead and trail >= prev_trail:
    w.write(0b10, 2)                                 # fits the previous window
    w.write(x >> prev_trail, 64 - prev_lead - prev_trail)
else:
    w.write(0b11, 2); w.write(lead, 5); w.write(sig & 63, 6)   # new window
    w.write(x >> trail, sig)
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

![Gorilla bits per point](images/gorilla_bits.png)

**What to look at:** timestamps (grey) cost 1.89 bits per point even with 3% of scrapes a second
late (640 of 719 deltas-of-deltas were 0). Values decide everything: repeats cost 1 bit (green,
right), so constants and integer gauges compress 41x and 23x, counters 5.5x. A gauge with **one
decimal** is nearly as bad as noise (56 vs 60 bits): 0.1 has no finite binary expansion, so 40.3
and 40.4 differ in almost every mantissa bit. The paper's 1.37 bytes (11 bits, dashed) reflects
Facebook's integer-heavy production mix. Practical rule: **emit integers** (bytes, milliseconds) and
round gauges.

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
customer's 21 errors became zero.

**Structured, not printf.** Emit one event per unit of work per service with **every** piece of
context, typed, with consistent field names and the `trace_id`:

```json
{"ts": 1700000123.05, "service": "checkout", "endpoint": "/api/v1/cart", "status": 503,
 "duration_ms": 41.7, "customer_id": "cust_4242", "build_id": "build_7f3a", "region": "us-east",
 "flag_new_cart": false, "trace_id": "db5b5fab8f4d3e27...", "retry_count": 1, "sample_rate": 1}
```

High-cardinality fields are welcome; a **columnar** store makes `GROUP BY customer_id WHERE status
>= 500` read two columns (the lineage of Facebook's Scuba, Honeycomb and ClickHouse-style stores).

**Dynamic sampling.** Uniform 1-in-$N$ throws away rare events with the common ones. Instead pick a
rate per key: rare keys and errors at 1, busy keys at $\text{count}/\text{target}$. Each kept event
records its `sample_rate`, and $\widehat{\text{count}} = \sum_{\text{kept}} \text{sample\_rate}_i$ is
unbiased: each event is kept with probability $1/\text{rate}$ and then counts $\text{rate}$ times.
`events.py`: 60,000 events (~170 bytes as JSON), one customer on one build failing 60% of the time
(21 of its 97 requests) among 0.3% background errors, 213 errors in total:

| Policy | Kept | Errors kept | Est. errors | Top suspect (`find_needle`) |
|---|---|---|---|---|
| uniform 1/20 | 3,036 (5.1%) | 7 / 213 | 140 | `region=us-west` (lift 2x): noise |
| dynamic, 200 per (endpoint, status) | 3,093 (5.2%) | **213 / 213** | 213 | `customer_id=cust_4242` (**lift 40x**) |

`find_needle()` is the idea behind Honeycomb's BubbleUp: compare each field value's share of
weighted errors with its share of traffic. Uniform sampling kept none of the needle's errors;
dynamic sampling, at the same volume, makes it jump out. The price: busy keys get noisier (the
check sees 1.6% error on the total, up to 9.2% on a busy endpoint where one event stands for ~90).

**Retention and hygiene.** Make log levels switchable at runtime; keep hot, indexed retention short
and archive to object storage ([`../blob_storage/`](../blob_storage/)); scrub secrets and PII at the
source *and* in the collector, and keep security audit logs as a separate, tamper-evident stream
with its own retention ([`../security/`](../security/) sections 16–17). **When not to use
events:** the 20 numbers behind alerts and SLOs are cheaper and exact as metrics.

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

`tracing.parse_traceparent` applies the spec's rules (lowercase hex, version `ff` invalid,
all-zero ids invalid); an invalid header starts a new trace, never fails the request. `tracestate`
carries vendor data and `baggage` application key-values.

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

In `trace_visual.py` every downstream header carries the *caller's* span id as its third field,
so a collector rebuilds the tree from spans arriving in any order (the check: on 3,000 checkouts,
one root, one trace id, every parent present). Our spans are timed by the caller, send → response
(OpenTelemetry's `CLIENT` kind), so they include both network legs; a `SERVER` span times only the
callee. Real systems record both: the gap is network plus queueing. They also come from
different clocks: a callee's span can appear to start before its caller sent the request
(milliseconds of skew are normal), so trace UIs and critical-path tools shift child spans to fit
inside the caller's client span rather than trusting raw cross-host timestamps.

**The critical path** is the chain of work that determined end-to-end latency; speeding up anything
off it changes nothing. `tracing.critical_path` finds it from timestamps alone:

```python
def walk(span):
    cursor = span.end
    for child in sorted(children[span], key=lambda c: c.end, reverse=True):
        if child.end > cursor:          # overlaps a child already on the path: parallel
            continue
        segments.append((span, child.end, cursor))
        walk(child)
        cursor = child.start
    segments.append((span, span.start, cursor))
```

The reference `longest_path_bruteforce` ignores timestamps and enumerates every path through the
request plan; on 150 random call trees (1–36 spans) lengths agree to 1e-9 and the spans match.
With server-only spans (`client_spans=False`) the return leg is invisible and 1 of the 150 trees
follows the wrong branch (exercise 3).

![Critical path](images/critical_path.png)

**What to look at:** left, the 61.5 ms checkout of `trace_visual.py`: catalog (12 ms) and cart
(9 ms) finish 30 ms before recommendations, so they are irrelevant; the red segments sum to exactly
61.46 ms, recommendations alone 70%. The visual's replay: halving recommendations' work cuts
latency 34% (61.5 → 40.4 ms), halving catalog's 0%. Right, over 4,000 traces: recommendations owns
59% of critical-path time, postgres 18%, pricing 10%, cart and redis 0%. Per-service latency
dashboards would have flagged postgres and cart as "slow" too; aggregated critical paths tell you
what to optimize (Uber's CRISP does exactly this over millions of Jaeger traces). Collectors also
derive per-edge RED metrics and service maps from spans, and **exemplars** (OpenMetrics) attach a
trace id to individual histogram observations, so the p99 spike on a dashboard links straight to a
slow trace (exercise 7).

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
  every slow trace, and $p$ of the rest. Costs: buffer memory (~1.5 GB at 50 MB/s for a 30-s
  decision window) and routing all spans of a trace to one collector (consistent hashing on the
  trace id, [`../partitioning/`](../partitioning/)).
- **Independent coins per service** are broken: a $k$-span trace is complete with probability $p^k$.

On 20,000 simulated checkouts (305 errors, 1.52%; p99 224.1 ms):

| Policy | Traces stored | Error traces kept |
|---|---|---|
| head, $p = 0.01$ | 0.95% | 0.0% (expected ~3 of 305; got 0) |
| head, $p = 0.1$ | 9.58% | 8.9% |
| tail: errors + slower than p99, then $p = 0.01$ | 3.43% | **100%** |
| tail: errors + slower than p99, then $p = 0.1$ | 11.82% | **100%** |
| independent coin per service, $p = 0.5$ | 99.9% have *some* span | complete: 0.08% ($0.5^{10} = 0.10\%$) |

![Head vs tail sampling](images/sampling.png)

**What to look at:** left, head sampling is the diagonal (to keep 90% of errors, store 90% of
traces); tail sampling keeps 100% of errors from a floor of ~2.5% of traffic (errors + slow), and
$p$ only adds baseline. Right, with a coin per service a 10-span trace at $p = 0.9$ is complete only
35% of the time (orange circles measured on checkout traces); a propagated decision (dashed) keeps
every sampled trace whole. Practical designs combine a small head-sampled baseline, force-keep
flags for interesting requests, and a tail-sampling collector tier, and record the sampling
probability in each span so counts can be re-weighted (section 8).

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
total outage for 43.2. **Choosing the number:** dependencies multiply (three serial dependencies at
99.9% give at most $0.999^3 = 99.7\%$ without fallbacks, [`../reliability/`](../reliability/)); users
cannot see past their own network, so extra nines beyond it cost a lot and buy little; and a tighter
SLO than needed slows every team. An **error budget policy**, agreed by product and engineering
leadership before the first incident, gives the SLO teeth: when the budget is gone, freeze
non-critical launches and prioritize reliability work until it recovers.

In `slo.py`'s healthy but noisy month (0.02% background errors, two short deploy blips a day) the
service spends **28%** of its budget with no incident at all, 20 points from the background alone
($0.0002 / 0.001$). That is what the budget is for.

## 12. Alerting on SLOs: multiwindow, multi-burn-rate

**The problem.** "Page if errors > 0.1% over 5 minutes" sends 60 pages in a healthy month. "Page if
the 30-day ratio > 0.1%" pages days late. You want fast pages for fast burns, slow ones for slow
burns, none for blips, and pages that stop soon after the fix.

```math
\text{burn rate } B = \frac{\text{error ratio}}{1 - \text{SLO}},
\qquad
\text{budget consumed in window } w = B \times \frac{w}{\text{period}}
```

$B = 1$ spends exactly the budget in 30 days; $B = 14.4$ spends it in $720/14.4 = 50$ hours. Solving
the second formula for $B$ gives the Google SRE workbook's parameters ("Alerting on SLOs", 2018)
for a 720-hour period:

| Severity | Long window | Short window | Budget consumed | $B$ = fraction x 720 h / window | Error ratio at 99.9% |
|---|---|---|---|---|---|
| page | 1 h | 5 min | 2% | $0.02 \times 720 / 1 = \mathbf{14.4}$ | 1.44% |
| page | 6 h | 30 min | 5% | $0.05 \times 720 / 6 = \mathbf{6}$ | 0.6% |
| ticket | 3 days | 6 h | 10% | $0.10 \times 720 / 72 = \mathbf{1}$ | 0.1% |

A rule fires when the error ratio over the long **and** the short window both exceed
$B(1 - \text{SLO})$ (`slo.evaluate`). The long window gives significance; the short one (1/12 of it) makes
the alert stop within minutes of the fix.

**Detection time.** After a step to error ratio $e$ with flat traffic, the long window reaches the
threshold after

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

![Burn-rate detection time](images/burn_rate_detection.png)

**What to look at:** left, detection time vs error ratio: lines of slope −1, simulated circles on
the formula, each rule starting at its minimum detectable error ratio. The naive 5-minute rule
(grey) is fastest by far, which is its problem. Right, budget spent at firing: flat at 2%, 5% and
10% (the workbook table), and 0.012% for the naive rule: it pages for events that matter to nobody.

![Burn-rate timeline](images/burn_rate_timeline.png)

**What to look at:** a simulated day with a 35-minute outage at 4% errors, then a 5-hour slow burn
at 1%. The 1-hour and 6-hour windows ramp linearly; the 5- and 30-minute windows track the minute
data. When each rule pages (`make_figures.py` prints these):

| Rule | 35-min outage at 4% | 5-h slow burn at 1% |
|---|---|---|
| 1 h @14.4x alone | fires at +21 min (2.6% spent), **keeps paging 38 min after the fix** | silent (it spent 9.3%) |
| 1 h / 5 min @14.4x | fires at +21 min, **stops 3 min after the fix** | silent |
| 6 h / 30 min @6x | silent (the outage spent 4.4%) | fires at +225 min (7.3% spent), stops 12 min after |

The short window turns a 38-minute stale page into a 3-minute one, and you need *both* page rules:
the slow burn (1% < 1.44%) spent more budget than the outage. (The formula says 216 minutes and 5%;
the burn ran at peak traffic, so more requests, and more budget, per minute.)

![Alert strategies compared](images/alert_strategies.png)

**What to look at:** five strategies on the same six simulated months, each with 12 random incidents
(error ratio 0.05–30%, 3 minutes to 6 hours) plus diurnal traffic and deploy blips; "significant" =
spent at least 2% of the monthly budget.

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

**Low traffic.** At 20 requests a minute one failure is 5% errors (50x burn). Require a minimum
event count, add synthetic probes, group small services into one SLO, or use a time-based ("bad
minutes") SLO. **When not to use burn rates:** certificate expiry, disks filling up, missed backups:
use cause-based tickets with lead time.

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
dashboards that depend on what they monitor (section 16, AWS Kinesis).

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
An unnecessary rollback is cheap; an extra hour of outage while debugging is not. Hence "what changed
in the last hour?" is the first question. Measure response (time to detect, acknowledge, mitigate,
resolve) as **distributions**: incident durations are heavy-tailed, so a quarterly mean is dominated
by one or two incidents (an argument the Verica Open Incident Database report made publicly).

**Blameless postmortems** for every SEV1/SEV2 and every page that spent meaningful budget. Assume
people acted reasonably given what they knew; "human error" starts the investigation, it does not
end it. Contents: impact in numbers (requests failed, budget spent); a timeline including when the
first *signal* appeared vs when a human knew (that gap is a monitoring finding); root cause and
contributing factors; what went well, badly, and where you got lucky; action items with owners that
remove a *class* of failure rather than "be more careful".

## 15. Continuous profiling, and the cost of observability

**Continuous profiling.** Metrics say CPU is 80%, traces say which call is slow, neither says which
*function* burns the CPU. A sampling profiler records stacks on the order of 100 times a second and
aggregates them into a **flame graph** (Brendan Gregg; width = share of samples). Run continuously on
the fleet at negligible overhead (Google-Wide Profiling, IEEE Micro 2010, sampled machines and time
windows), it finds the fleet's most expensive functions (often serialization, compression, allocation,
logging itself), diffs before and after a deploy, and, with a span-id label on samples, explains why
*one* request was slow. eBPF profilers need no code changes.

**The cost of observability** for a service at 10,000 req/s ($2.59 \times 10^{10}$ requests a month),
with **assumed** prices (vendors and self-hosting differ widely; the shape is the point):

| Signal | Volume assumption | Per month | Assumed price | Cost | Main lever |
|---|---|---|---|---|---|
| Logs / events, 100% | 1 KB per request | 25.9 TB | \$0.50 / GB | ~\$13,000 | dynamic sampling to 5%: ~\$650 |
| Traces, 100% | 10 spans x 500 B | 130 TB | \$0.50 / GB | ~\$65,000 | tail sampling to ~3.5%: ~\$2,300 |
| Metrics | 200,000 active series, 10 s | ~71 GB (1.37 B/point) | \$0.05 / series | ~\$10,000 | labels, cardinality budgets |

Logs and traces scale with **traffic** (lever: sampling with weights); metrics scale with
**cardinality** (lever: labels; the bytes are tiny thanks to section 7); retention multiplies
everything. Make the cost visible per team and treat an unbounded label or a hot-loop DEBUG log as an
incident.

## 16. Case studies

### Google Dapper: tracing a planet-scale RPC fleet

**Context.** Google's services were deep trees of RPCs owned by many teams across many machines.

**Problem.** Nobody could tell which service made a request slow, and hand-instrumenting every
service was not an option.

**What they did.** Dapper put trace and span ids into a few ubiquitous libraries (the RPC
system, threading and control-flow libraries), so context propagation was transparent to
application code (section 9). Spans were written to local log files and collected *out of band*
by daemons into Bigtable, one row per trace, so tracing never sat on the request path. To keep
overhead low the first production version sampled uniformly, 1 in 1,024 traces (head sampling,
section 10), later made adaptive.

**Trade-off / what it cost.** Head sampling makes rare events rare in the data too; out-of-band
collection delays traces.

**Lesson for your interviews.** "Propagate context in the shared RPC library, collect out of band,
and sample: tracing must cost almost nothing on the request path or it will be turned off."

**Source.** Sigelman et al., *Dapper, a Large-Scale Distributed Systems Tracing Infrastructure*,
Google Technical Report, 2010.

### Facebook Gorilla: an in-memory TSDB from two compression tricks

**Context.** Facebook's Operational Data Store (ODS) held its monitoring time series in HBase and
fed dashboards and alerts across the company.

**Problem.** Queries over recent data were too slow for interactive debugging and automated
analysis; most queries hit the last few hours.

**What they did.** Gorilla, a write-through in-memory cache of the last 26 hours in front of
HBase, made affordable by delta-of-delta timestamps and XOR value compression (section 7,
`gorilla.py`): on average 1.37 bytes per point instead of 16. The paper reports a 73x reduction
in query latency and 14x higher query throughput compared with the HBase-backed store. It favours
availability for writes and reads over strict durability (losing a little monitoring data is
acceptable). It was later open-sourced as Beringei.

**Trade-off / what it cost.** Compression is per series and sequential (decode from the block
start); random float noise barely compresses; long-term history stays in the slower store.

**Lesson for your interviews.** "Monitoring data is regular in time and slow-changing in value;
exploit both and the hot window fits in RAM. Monitoring may drop a few points but must stay up."

**Source.** Pelkonen et al., *Gorilla: A Fast, Scalable, In-Memory Time Series Database*, VLDB
2015.

### Datadog DDSketch: percentiles you can merge

**Context.** Datadog ingests latency distributions from very many hosts and must answer p50 to
p99.9 at any aggregation (per host, service, tag, time range).

**Problem.** Existing sketches gave rank-error guarantees (useless on long tails, where p99 and
p99.5 can differ by 2x), were not fully mergeable, or needed the value range in advance.

**What they did.** DDSketch: log-spaced buckets with $\gamma = \frac{1+\alpha}{1-\alpha}$, giving
relative error at most $\alpha$ for every quantile, exact merges by adding bucket counts, and a
bounded-size variant that collapses the lowest buckets (section 5, `sketches.DDSketch`, checked
against exact quantiles). Implementations are open source in several languages.

**Trade-off / what it cost.** Accuracy is relative, so tiny values near zero need special
handling; collapsing sacrifices the low quantiles; a logarithm per insert (or a cheaper
approximation of it).

**Lesson for your interviews.** "For latency, ask for relative error and mergeability. Log buckets
give both; average-of-percentiles gives neither."

**Source.** Masson, Rim and Lee, *DDSketch: A Fast and Fully-Mergeable Quantile Sketch with
Relative-Error Guarantees*, VLDB 2019; Datadog engineering blog, 2019.

### Google SRE workbook: alerting on SLOs

**Context.** Google SRE teams page on SLOs rather than on resource thresholds.

**Problem.** Simple SLO alerts either page on every blip (short windows) or detect too late and
keep firing long after recovery (long windows).

**What they did.** The workbook walks through six alerting designs of increasing quality and
lands on **multiwindow, multi-burn-rate** alerts: page on 2% of the budget burned in 1 hour
(14.4x, with a 5-minute short window) or 5% in 6 hours (6x, 30 minutes), ticket on 10% in 3 days
(1x, 6 hours). Section 12 derives the table and `slo.py` reproduces its behaviour: 100%
precision on six simulated months, 3-minute resets, while a naive threshold paged 499 times.

**Trade-off / what it cost.** More rules to reason about; slow detection of small incidents by
design; poor behaviour at very low traffic.

**Lesson for your interviews.** "Alert on budget burn, not on raw error rates: long window for
significance, short window for reset, two speeds for fast and slow burns."

**Source.** Beyer, Murphy, Rensin, Kawahara and Thorne (eds.), *The Site Reliability Workbook*,
chapter "Alerting on SLOs", O'Reilly, 2018.

### Uber: Jaeger for traces, M3 for metrics

**Context.** Uber grew to thousands of microservices across several data centers.

**Problem.** Requests crossed so many services that latency and failures were hard to attribute;
the metrics pipeline outgrew its earlier Graphite-based setup.

**What they did.** Jaeger, a Dapper/Zipkin-style tracing system (section 9), open-sourced in 2017
and a graduated CNCF project since 2019. Uber later published CRISP, which computes the critical
path of every trace (section 9, `tracing.critical_path`) and aggregates millions of them per
endpoint across its roughly 40,000 endpoints, to find which downstream calls actually set
end-to-end latency.
M3, a metrics platform (M3DB storage, aggregation tier, Prometheus-compatible query), open-sourced
in 2018; its storage compresses with a Gorilla-derived scheme (section 7) and it downsamples for
long retention.

**Trade-off / what it cost.** An in-house observability stack needs a dedicated platform team.

**Lesson for your interviews.** "At a few thousand services, observability is a platform with its
own SLOs, capacity planning and cardinality controls."

**Source.** Uber Engineering blog: *Evolving Distributed Tracing at Uber Engineering* (2017) and
*M3: Uber's Open Source, Large-scale Metrics Platform for Prometheus* (2018); Zhang et al.,
*CRISP: Critical Path Analysis of Large-Scale Microservice Architectures*, USENIX ATC 2022.

### Facebook Scuba and Honeycomb: wide events

**Context.** Facebook's Scuba stored sampled, wide, structured events in memory and let engineers
slice them by any column within seconds. Honeycomb's founders had used Scuba at Facebook and
built a commercial system around the same idea.

**Problem.** Pre-aggregated metrics cannot answer high-cardinality questions ("which build,
which customer") during novel incidents.

**What they did.** One wide event per unit of work with many fields, a columnar store, sampling
with recorded sample rates (dynamic and tail-based; Honeycomb's open-source Refinery proxy), and
tools like BubbleUp that compare field distributions between failing and healthy events (section
8, `events.find_needle`).

**Trade-off / what it cost.** Event volume scales with traffic, so sampling is mandatory; ad hoc
queries over raw events are costlier than reading a precomputed counter.

**Lesson for your interviews.** "Metrics tell you that something is wrong; wide events with
high-cardinality fields tell you for whom and why."

**Source.** Abraham et al., *Scuba: Diving into Data at Facebook*, VLDB 2013; Majors, Fong-Jones
and Miranda, *Observability Engineering*, O'Reilly, 2022.

### Postmortem: AWS Kinesis, us-east-1, November 2020

**Context.** Kinesis Data Streams in us-east-1, used internally by other AWS services, including
CloudWatch (metrics and logs) and Cognito.

**Problem.** A capacity addition to the Kinesis front-end fleet pushed every front-end server over
an operating-system limit on threads (each server kept threads for communicating with each other
server). Front-ends could not build their shard maps, requests failed, and recovery was slow
because servers had to be restarted gradually. Dependent services degraded, CloudWatch among
them, so monitoring was impaired during the incident. AWS also wrote that it could not update the
Service Health Dashboard at first because the tool used to post updates depended on Cognito,
which was itself impacted.

**What they did.** Per AWS's summary: moved to fewer, larger servers (fewer threads), added
fine-grained alarming on thread consumption (a USE saturation signal, section 2), planned
cellularization of the front-end fleet, and changed the status-communication process so it no
longer depended on the affected services.

**Trade-off / what it cost.** Hours of impact across many services in the region.

**Lesson for your interviews.** "Your monitoring and your status page must not depend on the
system they report on; alarm on resource limits (threads, file descriptors) before you hit them."

**Source.** AWS, *Summary of the Amazon Kinesis Event in the Northern Virginia (US-EAST-1)
Region*, November 2020.

**Full analysis:** [`case_studies/postmortems.md`, incident 12](../case_studies/postmortems.md#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25): timeline, contributing factors and every fix.

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Signals | adds metrics and logs to their service | defines RED/USE standards and a shared instrumentation library | defines which questions the org must answer in 5 minutes during an incident, and funds the platform to answer them |
| Percentiles | knows p99 matters | ships histograms with SLO-aligned buckets, never averages quantiles | chooses mergeable sketches fleet-wide; knows when exact counters suffice |
| SLOs | knows the SLO of their service | writes SLOs with product, multiwindow burn-rate alerts | ties error budgets to release policy and planning; SLOs on user journeys across teams |
| Alerting | fixes noisy alerts | symptom-based paging, runbooks, on-call health metrics | treats pages per shift as an org-level health metric; deletes alerts nobody acts on |
| Cost | notices a big bill | sampling and cardinality limits | per-team observability budgets, retention tiers, unit cost per request, build vs buy |
| Incidents | mitigates well | runs incidents as IC, writes good postmortems | turns postmortem themes into roadmap items; measures whether a class of failure disappeared |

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
  services each have their own `latency_ms`/`duration_seconds`/`resp_time`. Put a vendor-neutral
  collector tier in between so the backend can change without touching services.
- **SLOs are a social contract.** The math is easy; getting product to accept a launch freeze when
  the budget is gone is the hard part. Agree the policy before the first incident.
- **Blast radius of telemetry.** One label with user ids can take down the shared metrics backend
  for the whole company: enforce cardinality limits per tenant (cells and quotas from
  [`../architecture/`](../architecture/) apply to the observability platform too).

## 18. Practical tips, debugging and common interview mistakes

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

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. Monitoring vs observability: what is the difference, and what drives the cost of each signal?
   <details><summary>Answer</summary>

   Monitoring answers predefined questions (known unknowns) with aggregates: dashboards, alerts.
   Observability lets you ask new questions of existing telemetry (unknown unknowns). Cost
   drivers: metrics scale with **cardinality**, logs and events with **traffic x bytes**, traces
   with **traffic x spans** (hence sampling), profiles with hosts (small).

   </details>

2. Golden signals, RED and USE: what are they and when do you use each?
   <details><summary>Answer</summary>

   Golden signals: latency, traffic, errors, saturation (any user-facing system). RED: rate,
   errors, duration (every service: what users feel). USE: utilization, saturation, errors (every
   resource: where the bottleneck is). Measure the latency of successes and failures separately.

   </details>

3. Counter, gauge, histogram, summary: what is legal on each, and how are counter resets handled?
   <details><summary>Answer</summary>

   Counter: `rate()`/`increase()`, never the raw value; gauge: avg/min/max; histogram: sum across
   hosts and time, then estimate quantiles; summary: cannot be aggregated. Any decrease means a
   restart, so the new value is the increase since (`metrics.increase`): 718,395 of 721,112
   requests vs 252,232 for `last - first`. Always `rate()` before `sum()`.

   </details>

4. Why can you not average p99s across hosts? How do you get the fleet p99?
   <details><summary>Answer</summary>

   A percentile depends on each part's count and shape. Mean of ten host p99s: 487 ms, true p99:
   615 ms, and the error flips sign with the traffic mix. Ship mergeable summaries (identical
   histogram buckets or DDSketch), add them, take the quantile once. Same over time.

   </details>

5. How does `histogram_quantile` work, what is its error, and how do you bucket a 300 ms SLO?
   <details><summary>Answer</summary>

   Linear interpolation inside the bucket holding rank $q \cdot n$; error bounded by the bucket
   width (our p99 of 320 ms reads 399 ms with default buckets). Put a boundary exactly at 300 ms:
   the SLI "fraction under 300 ms" becomes an exact ratio of two counters.

   </details>

6. Derive DDSketch's guarantee. How many buckets for 1 us to 1 h at 1%?
   <details><summary>Answer</summary>

   $\gamma = \frac{1+\alpha}{1-\alpha}$, bucket $\lceil \log_\gamma x \rceil$, estimate
   $\frac{2\gamma^k}{\gamma+1}$: the relative error at both bucket edges is
   $\frac{\gamma-1}{\gamma+1} = \alpha$, for any quantile. Buckets:
   $\ln(3.6 \times 10^9)/\ln\gamma \approx 22/0.02 = 1{,}101$. Merge = add counts, identical to the sketch of the union.

   </details>

7. Compare fixed buckets, HDR, DDSketch and t-digest.
   <details><summary>Answer</summary>

   Fixed: exact merges and thresholds, error = bucket width. HDR: relative error $2^{-(p+1)}$, fast,
   preallocates its range. DDSketch: relative error $\alpha$ everywhere, sparse, exact merge,
   collapsible. t-digest: very accurate at extremes, compact, no hard relative bound, approximate
   merge. Log-spaced options all reach ~1% at 100–200 buckets.

   </details>

8. A team wants latency metrics labelled by customer (50,000 customers). Response?
   <details><summary>Answer</summary>

   Series multiply: 14 x 50 services x 20 instances x 30 endpoints x 50,000 = $2 \times 10^{10}$; the
   shared TSDB falls over. Put `customer_id` in sampled wide events and traces; keep a metric only
   for a bounded set (tier, top accounts); enforce cardinality limits at ingestion.

   </details>

9. Explain Gorilla compression. Why does a one-decimal CPU gauge compress badly?
   <details><summary>Answer</summary>

   Delta-of-delta timestamps (`0` for an unchanged interval) and XOR values (`0` same, `10` reuse the
   previous bit window, `11` new window). Ours: constant 3.1 bits/point, integer gauge 5.7, counter
   23, one-decimal gauge 56, random 60. 40.3 has an infinite binary expansion, so consecutive values
   differ in most mantissa bits. Emit integers or round.

   </details>

10. Estimate RAM for 26 hours of 10 million series at 10 s, with and without Gorilla.
    <details><summary>Answer</summary>

    $26 \times 3{,}600 / 10 = 9{,}360$ points x $10^7$ series = $9.4 \times 10^{10}$ points: 1.5 TB raw
    (16 B), 128 GB at 1.37 B, plus KBs of index per series (10–40 GB). In-memory becomes feasible.

    </details>

11. Pull vs push for metrics?
    <details><summary>Answer</summary>

    Pull: the server controls load, `up` gives liveness for free, targets stay simple; needs
    discovery and reachability, awkward for short jobs. Push: batch jobs, NAT, serverless, events;
    the backend must absorb bursts and needs heartbeats to tell "down" from "quiet". Big systems use
    both.

    </details>

12. What is dynamic sampling and why are its counts unbiased?
    <details><summary>Answer</summary>

    A keep rate per key (rare keys and errors at 1, busy keys at count/target); each kept event
    stores `sample_rate`, and $\mathbb{E}[\sum \text{sample\_rate}] = $ the true count. Same 5% volume
    as uniform 1/20: 213/213 errors kept instead of 7, and the broken customer found (40x lift).

    </details>

13. How does W3C trace context propagate, including through a queue?
    <details><summary>Answer</summary>

    `traceparent: 00-<trace id>-<parent span id>-<flags>`; each service opens a span under the
    incoming parent and sends its own span id on. Invalid headers start a new trace. Through a queue,
    put the context in message headers; the consumer span *links* to the producer span.

    </details>

14. How do you compute a trace's critical path and why does it matter?
    <details><summary>Answer</summary>

    Walk back from the root's end, repeatedly picking the child that finished last before the cursor
    and recursing; gaps are the parent's own time. Only critical-path work moves end-to-end latency:
    halving recommendations cut our checkout 34%, halving catalog 0%. Use client-side timings so
    network legs are visible.

    </details>

15. Head vs tail sampling, and why must the decision be propagated?
    <details><summary>Answer</summary>

    Head: cheap, consistent, blind (keeps 8.9% of errors at $p = 0.1$). Tail: buffers whole traces,
    keeps 100% of errors and slow traces at 3.4% of volume, costs collector memory (~1.5 GB for 30 s
    at 50 MB/s) and trace-id routing. Independent coins give complete traces with probability $p^k$
    (0.08% at $p = 0.5$, 10 spans).

    </details>

16. SLI, SLO, SLA, error budget: define them. What is 99.9% over 30 days in minutes?
    <details><summary>Answer</summary>

    SLI: good / valid events, measured near the user. SLO: its target over a window. SLA: a contract
    with penalties, looser than the SLO. Budget: $1 - \text{SLO}$ of events, spent on change.
    99.9% = 43.2 minutes of full outage (or 432 minutes at 10% errors); 99.99% = 4.32 minutes.

    </details>

17. Derive the SRE workbook's burn rates 14.4, 6 and 1.
    <details><summary>Answer</summary>

    Budget consumed $= B \cdot w / \text{period}$, so $B = \text{fraction} \times 720 / w_{\text{hours}}$:
    $0.02 \times 720 / 1 = 14.4$, $0.05 \times 720 / 6 = 6$, $0.10 \times 720 / 72 = 1$. At 99.9%:
    error ratios 1.44%, 0.6%, 0.1%. At 14.4x the budget lasts 50 hours.

    </details>

18. How fast does the 1 h 14.4x rule catch a total outage, and why is the budget spent at detection
    constant?
    <details><summary>Answer</summary>

    $t = B(1-\text{SLO})w/e = 14.4 \times 0.001 \times 60 = 0.86$ min. Spent
    $= e t / ((1-\text{SLO}) \cdot \text{period}) = Bw/\text{period} = 2\%$ for any $e$ above the threshold. Below 1.44% it never
    fires; the 6 h 6x rule covers that.

    </details>

19. Why add a short window to a burn-rate alert?
    <details><summary>Answer</summary>

    A 1-hour window keeps averaging in errors after the fix, so the page stays on (38–46 minutes in
    our simulations). Also requiring the 5-minute window (1/12 of the long one) resets it within
    minutes (3) without slowing detection.

    </details>

20. After a deploy p99 doubled; p50 and errors are flat. Investigate.
    <details><summary>Answer</summary>

    Confirm with merged histograms; roll back if the SLO burns. Slice by version (canary vs
    baseline), endpoint, region, instance. Read critical paths of slow exemplar or tail-sampled
    traces vs fast ones; check saturation (GC, pools, queues, retries) and a CPU profile diff. A
    tail-only shift usually means queueing or contention.

    </details>

21. Users report errors but dashboards are green. Why?
    <details><summary>Answer</summary>

    The SLI is measured too far from users (DNS, TLS, load balancer, CDN failures never reach server
    metrics), counts the wrong thing (200s with error bodies), averages away a minority (one region
    or app version), or the pipeline is stale. Fix: edge or client SLIs, probes, per-segment SLOs,
    meta-monitoring.

    </details>

22. A low-traffic service (20 req/min at night) pages on single failures. What do you do?
    <details><summary>Answer</summary>

    One failure is 5% errors, 50x burn. Require a minimum event count, add synthetic probes, group
    small services into one SLO, use longer windows, or use a time-based ("bad minutes") SLO.

    </details>

23. Design alerting for a new API with 99.9% availability and 300 ms p99 SLOs. (principal-level)
    <details><summary>Answer</summary>

    SLIs at the load balancer (non-5xx ratio; fraction under 300 ms with a bucket boundary there).
    Pages: 1 h/5 min 14.4x and 6 h/30 min 6x per SLI; tickets at 3 d/6 h 1x; minimum-traffic guard.
    Causes (saturation, cert expiry) as tickets and dashboards. Runbooks, owner routing, a written
    budget policy, a weekly page review, meta-monitoring with a dead man's switch.

    </details>

24. The observability bill grew 3x while traffic grew 1.5x. Plan? (principal-level)
    <details><summary>Answer</summary>

    Make cost visible per team and signal. Usual causes: cardinality and logs. Levers: cardinality
    budgets at ingestion, drop per-instance labels after aggregation, weighted dynamic and tail
    sampling, tiered retention, events instead of log spam. Track cost per million requests; keep a
    vendor-neutral collector so build-vs-buy stays open.

    </details>

25. Who monitors the monitoring, and how do you keep it independent? (principal-level)
    <details><summary>Answer</summary>

    A minimal separate stack watching ingestion lag, rule evaluation and alert delivery; a dead
    man's switch (an always-firing alert whose absence pages); paging and status pages outside the
    failure domain (AWS Kinesis 2020: CloudWatch impaired, status tool depended on Cognito). The
    alert path must work with its dependencies down.

    </details>

26. You are incident commander for a SEV1. First 15 minutes?
    <details><summary>Answer</summary>

    Declare severity, one channel, assign ops lead (sole hands on production), comms lead and scribe.
    Ask what changed; push mitigation first (rollback, flag off, drain the cell, shed load); set the
    next update time. Do not debug yourself.

    </details>

## 20. Exercises

1. **Break it (DDSketch).** In `DDSketch.value`, return `self.gamma ** k` (the bucket's upper
   edge) instead of `2 * self.gamma ** k / (self.gamma + 1)`. Predict the worst relative error
   (about $2\alpha$), run `observability_check.py` and watch section 2's first check fail. Then
   restore it and change `math.ceil` to `round` in `key()`: which check fails and why?
2. **Break it (counter resets).** In `metrics.increase`, replace the body of the loop with
   `total += cur - prev`. Which check fails, and by how much? Why can no query recover the truth if
   only the first and last samples are kept?
3. **Break it (alerts and traces).** (a) In `slo.evaluate`, drop the short-window condition and
   watch the reset check fail (3 → 42 minutes). (b) Change the default of `client_spans` in
   `tracing.execute` to `False`: the critical-path span check fails on 1 of 150 trees. Find that
   tree and explain which network leg the server spans cannot see.
4. **t-digest.** Implement a merging t-digest (scale function $k_1$) in `sketches.py`, add it to
   `fig_sketch_error_vs_memory`, and add a check that its p99 error is under 1% on the lognormal
   data at 100 centroids. Is it mergeable bucket-for-bucket like DDSketch? Show it is not.
5. **Signed values.** Extend `DDSketch` to negative numbers with a second store for $-x$ and a
   zero bucket; add a check on a distribution symmetric around 0 (e.g. clock-skew measurements).
6. **Downsampling.** Write `rollup(points, step)` that turns 10-s points into 5-minute
   (min, max, sum, count) tuples, encode each field with `gorilla.encode`, and check that
   `rate()` over rollups equals `rate()` over raw data and that averages computed from sum/count
   are exact. Why must you never store only the average?
7. **Exemplars.** Attach the trace id of one observation per histogram bucket (as OpenMetrics
   exemplars do) in `metrics.Histogram`, emit them in `render()`, and check that every exemplar's
   value lies in its bucket.
8. **A tail-sampling collector.** Spans of a trace arrive out of order over up to 2 s. Write a
   collector with a bounded buffer and a decision timeout; measure memory vs timeout and the
   fraction of traces decided before their last span arrived; check that a timeout above the
   maximum span delay leaves no trace incomplete.
9. **Error budget burndown and policy.** Add the 3-day/6-hour ticket rule and a function that
   returns the remaining budget per day of the month; plot it for `make_timeline(seed=5)` and mark
   the day the policy would freeze launches. Add a check that the remaining budget at day 30
   equals `1 - budget_used()`.
10. **Design (metrics platform).** Write a one-page design doc, using the templates in
    [`../principal/`](../principal/), for a metrics platform ingesting 50 million active series at
    a 10-s interval with 13 months of retention. Include the ingestion path, the TSDB layout
    (section 7), downsampling, cardinality limits, query fan-out, meta-monitoring and a cost
    estimate. Compare with [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md).
11. **Design (SLOs for LLM serving).** Define SLIs and SLOs (time to first token, time per output
    token, error ratio) and the alerting for an LLM inference platform
    ([`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md)). Which
    signals need high cardinality (model version, tenant) and where do they go?

## 21. Resources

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
