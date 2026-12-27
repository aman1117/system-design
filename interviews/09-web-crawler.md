# Design a web crawler

> **Asked at:** Google, Microsoft (Bing), Amazon, Meta, OpenAI-like labs (training data), Databricks · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`messaging`](../messaging/), [`probabilistic`](../probabilistic/) (Bloom, SimHash), [`blob_storage`](../blob_storage/), [`partitioning`](../partitioning/), [`reliability`](../reliability/) (rate limits, backoff), [`networking`](../networking/) (DNS), [`stream_processing`](../stream_processing/) (batch link analysis), [`storage_engines`](../storage_engines/)
> **Prerequisite reading:** sections 3 and 10 of [`probabilistic/README.md`](../probabilistic/README.md) with [`probabilistic/bloom.hpp`](../probabilistic/bloom.hpp) and [`probabilistic/minhash.hpp`](../probabilistic/minhash.hpp); the small-file problem in [`blob_storage`](../blob_storage/); queues and partitioning by key in [`messaging`](../messaging/).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A crawler is unusual: **you control the load you generate, but not the systems you load.** The
fleet is cheap; the hard parts are politeness to millions of servers you don't own, choosing
which of tens of billions of known URLs deserve a fetch today, dedup at ~200k checks per
second, and surviving infinite calendars, hostile servers and links into your own network.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify purpose, scale, freshness, politeness | Purpose drives freshness, dedup and storage |
| 5–10 | Estimates: pages/s, links/s, bytes, concurrency | Politeness and dedup, not bandwidth, bind |
| 10–15 | Internal APIs; URL, host, frontier and page stores | Partition by host; reversed-URL keys; packed files |
| 15–25 | Pipeline: frontier → fetch → store → parse → dedup → frontier | A loop with back-pressure, not a BFS script |
| 25–40 | Deep dives: frontier, URL dedup, content dedup, recrawl, storage | Mercator queues, Bloom semantics, SimHash, freshness math |
| 40–45 | Failures, traps, SSRF, evolution | Robots.txt edge cases, good citizenship |

## 1. Clarify the problem

- **What is the crawl for?** A search index wants fresh important pages and no duplicates; an
  archive wants every version; an ML-data crawl wants breadth and tolerates staleness. This doc
  builds a **search-engine crawler**.
- **Scale?** "Keep 10B pages fresh, each refreshed monthly on average, important pages far
  more often."
- **Content?** HTML; JavaScript rendering as a separate, costlier second pass.
- **Politeness and discovery?** robots.txt is mandatory; per-host limits; seeds, links,
  sitemaps and change notifications.

**Functional requirements:** fetch pages from seeds and discovered links; obey robots.txt and
per-host limits; store raw pages with fetch metadata; extract and normalize links; skip
already-known URLs and exact or near-duplicate content; recrawl by importance and change rate;
publish every fetch result to downstream indexers.

| Non-functional | Target |
|---|---|
| Throughput | ~3,900 pages/s sustained, capacity 6,000 |
| Politeness | 0 violations of robots.txt; ≤ 1 concurrent connection and an adaptive delay per host (negotiated hosts: their agreed concurrency, e.g. 12) |
| Freshness | the top 100M pages refetched within 24 h (needs negotiated rates for hosts owning > ~8k of them at the 1 s mean fetch time, ~43k only for instant responders, section 2); median page within 30 days |
| Durability | a fetched page is never lost once acknowledged (it is the input to everything downstream) |
| Discovery latency | a new URL from a frequently crawled page fetched within minutes if important |

**Out of scope:** indexing and ranking ([22-search-engine.md](22-search-engine.md)), the
deep web behind forms and logins, image and video crawling.

## 2. Back-of-the-envelope estimates

Assumptions (labelled; change them for your scenario): 10B pages refreshed on a 30-day average;
average HTML page 100 KB uncompressed, ~25 KB after compression; ~50 outlinks per page;
50B known URLs in total (most never fetched); mean fetch time 1 s including DNS, connect,
TLS and transfer; a day has 86,400 s.

**Fetch rate**

```math
\frac{10^{10} \text{ pages}}{30 \text{ days} \cdot 86{,}400 \text{ s}} = \frac{10^{10}}{2.59 \times 10^{6}} \approx 3{,}860 \text{ pages/s} \quad (333\text{M/day}); \text{ capacity } 1.5\times \approx 6{,}000
```

There is no external peak: **you choose the rate.** Headroom is for catch-up after an
outage, not for traffic spikes.

**Bandwidth and storage**

- In: $3{,}860 \times 100 \text{ KB} = 386$ MB/s ≈ 3.1 Gb/s uncompressed (less when servers
  gzip; 304 responses are tiny).
- Stored: $333\text{M} \times 25 \text{ KB} = 8.3$ TB/day, 250 TB per 30-day cycle; keep the
  latest two versions = **500 TB**.

**Concurrency (Little's law, [`estimation`](../estimation/))**

```math
L = \lambda W = 6{,}000 \text{ pages/s} \times 1 \text{ s} = 6{,}000 \text{ connections in flight}
```

($L$ = fetches in progress, $\lambda$ = fetches started per second, $W$ = seconds each one takes.) A
slow tail (timeouts at 30 s) can double that to ~12,000. An async fetcher holds ~2,000 connections,
so connections need only 6 machines; the 1.5x for catching up after an outage is already inside the
6,000 pages/s. Take 2x slack for what this count ignores (TLS, decompression, uneven hosts) and
survive a zone loss ($6 \times 2 \times 1.5 = 18$): **~18 fetcher machines**. Parsing (~10 ms of CPU
per page → 60 vCPU at 6,000 pages/s) runs on a separate, modest parser pool.

**Links and dedup checks**

- $333\text{M} \times 50 = 16.7\text{B}$ discovered links/day $= 193{,}000$ URL-seen checks/s.
- Exact set of 50B URLs as 8-byte fingerprints: 400 GB. Bloom filter at 1% false positives:
  $-\ln 0.01 / (\ln 2)^2 = 9.6$ bits per URL, $9.6 \times 5 \times 10^{10} = 480$ Gbit = **60 GB**
  (sizing from [`probabilistic/bloom.hpp`](../probabilistic/bloom.hpp)).
- 64-bit fingerprints at $n = 5 \times 10^{10}$: about $n^2/2$ pairs, each equal with chance
  $2^{-64}$, so the expected colliding pairs are
  $n^2/2^{65} = 2.5 \times 10^{21} / 3.7 \times 10^{19} \approx 68$. Harmless (68 lost URLs in 50B);
  use 96 bits if you want zero.

**Politeness math** — the constraint that actually binds. The frontier (section 6.1) waits
$\max(2 \text{ s},\ 10 \times t_{\text{fetch}})$ *after* a fetch completes, so one host's cycle is
that gap plus the fetch itself. At the 1 s mean fetch time:

```math
T_{\text{host}} = \max(2,\ 10 \times 1) + 1 = 11 \text{ s} \quad\Rightarrow\quad 3{,}860 \times 11 \approx 42{,}000 \text{ hosts in active rotation}
```

(One host gives one page every 11 s, so 3,860 pages/s need 3,860 × 11 hosts taking turns:
about 1,300 per frontier shard over 32 shards; a 2 s gap alone would suggest only 7,700, which
is why ignoring the adaptive term under-sizes the frontier ~5x). And a single site with 100M
pages, even allowed 10 requests/s, takes $10^{8} / 10 = 10^{7}$ s = **116 days** to crawl fully.

**Freshness versus the per-host rate.** The default policy caps any host at
$86{,}400 / 2 = 43{,}200$ fetches/day even when it answers instantly, and at
$86{,}400 / 11 \approx 7{,}900$/day at the 1 s mean. The NFR "top 100M pages within 24 h" is
therefore infeasible for any host that owns more than ~8k of those pages at the 1 s mean (~43k
only for a host that answers instantly): a site with 1M of
them needs $10^{6} / 86{,}400 \approx 12$ fetches/s, about 130x its default rate. Big hosts get
**negotiated per-host rates** (an allow-list entry with an agreed requests/s and concurrency,
e.g. 12/s with $L = \lambda W = 12$ connections at 1 s, backed off automatically on 429/5xx or
latency growth), and the rest of their freshness comes from sitemaps with `lastmod`, feeds and
change notifications plus conditional GETs (section 6.4), so most of the budget is cheap 304s.

**So what?**

1. The fleet is small; **the frontier and dedup at ~200k checks/s are the real design.**
2. Big sites cannot be refreshed by brute force: sitemaps, conditional GETs and change
   notifications matter more than machines.
3. 333M pages/day must not become 333M objects/day in object storage (section 6.5).
4. Everything is partitioned **by host**: politeness, robots.txt, DNS and dedup locality.

## 3. API design

The crawler has no public API; its interfaces are internal RPCs and event contracts.

**Frontier service** (gRPC), partitioned by host:

```protobuf
service Frontier {
  rpc Enqueue(EnqueueRequest) returns (EnqueueResponse);   // discovered or scheduled URLs
  rpc Lease(LeaseRequest) returns (LeaseResponse);         // fetcher asks for work
  rpc Complete(CompleteRequest) returns (CompleteResponse); // result of a leased fetch
}
message LeaseRequest  { string fetcher_id = 1; uint32 max_urls = 2; }
message LeasedUrl     { string url = 1; bytes url_fp = 2; string lease_id = 3;
                        int64 deadline_ms = 4; string etag = 5; int64 last_modified = 6; }
message CompleteRequest {
  string lease_id = 1; uint32 http_status = 2; uint32 fetch_ms = 3;
  bytes content_sha256 = 4; fixed64 simhash = 5; string blob_ref = 6;  // warc file + offset
  uint32 outlinks = 7; bool not_modified = 8;
}
```

- `Lease` returns due URLs with a deadline (the visibility timeout of
  [`messaging/work_queue.hpp`](../messaging/work_queue.hpp)); an expired lease puts the URL back,
  so a crashed fetcher loses nothing.
- `Complete` is idempotent by `lease_id` and updates the host's next-allowed time; `Enqueue`
  is idempotent by URL fingerprint.

**Fetch-result event** (Kafka topic `fetched-pages`, keyed by host so per-host order holds):

```json
{
  "url": "https://www.example.com/a/b",
  "final_url": "https://www.example.com/a/b/",
  "status": 200,
  "fetched_at": "2026-11-18T12:00:03Z",
  "content_type": "text/html; charset=utf-8",
  "blob_ref": {"file": "warc/2026/11/18/fetcher-07-000123.warc.zst", "offset": 81723392, "length": 23811},
  "content_sha256": "9f2c...",
  "simhash": "0x8e3f19a0c47b2d11",
  "duplicate_of": null
}
```

Consumers (indexer, link-graph builder) treat it as at-least-once and dedupe by
`(url_fp, fetched_at)`. **Webmaster contract:** a user agent with a contact URL, IPs verifiable
by reverse DNS, robots.txt obeyed, and a ping endpoint for sites that push changes.

## 4. Data model and storage choice

| Table | Store | Key | Main fields |
|---|---|---|---|
| URL table | Wide-column LSM store (Bigtable/HBase/Cassandra class) | **Reversed-host URL**, e.g. `com.example.www/a/b` | `url_fp, first_seen, last_fetch, next_fetch, status, etag, last_modified, content_sha256, simhash, change_rate, importance, fail_count` |
| Host table | Same store, small | registered domain + host | `robots_rules, robots_fetched_at, ip_addrs, dns_expiry, delay_ms, error_rate, budget_per_day` |
| Frontier queues | Per-shard disk-backed queues (append files or embedded LSM), heads in RAM | shard = hash(registered domain) | front (priority) queues and per-host back queues |
| Page store | Object storage, ~1 GB WARC-style files, zstd per record | `warc/{date}/{fetcher}-{seq}` | records: request, response headers, body |
| Content index | LSM store | `content_sha256` | first `blob_ref`, count of URLs sharing it |
| Near-dup tables | In-memory sorted arrays (section 6.3) | permuted SimHash blocks | `simhash -> url_fp` |
| Link graph | Append-only files in the lake | `(src_fp, dst_fp)` | anchor text, fetched_at |

**Why reversed-host keys?** In a sorted store `com.example.www/...` keeps a host's pages, and a
domain's hosts, contiguous: one range scan per host for recrawl scheduling, and better
compression. It is Bigtable's "webtable" layout.

**Why partition by registered domain?** Politeness, robots.txt, DNS and budgets become
single-shard decisions; the skew of enormous domains is capped by politeness itself. Shards are
assigned by consistent hashing ([`partitioning/hashing.hpp`](../partitioning/hashing.hpp)), so a
new shard moves ~1/N of the hosts.

| Access pattern | Rate | Store | Note |
|---|---|---|---|
| URL seen? | 193k/s | Per-shard Bloom + batched merge with URL table | section 6.2 |
| Next due URLs for a host | ~3,900/s leased | Frontier back queues | O(log hosts) pop from a host heap: twice the hosts, one more step |
| Robots/DNS for a host | per host per day | Host table, cached on fetchers | 24 h robots cache |
| Append page | 3,900/s | Buffered WARC file, one PUT per GB | section 6.5 |
| Exact / near-dup lookup | 3,900/s each | Content index / SimHash tables | section 6.3 |
| Recrawl scan | continuous | URL table range scans by host | `next_fetch <= now` |

## 5. High-level design

```mermaid
flowchart LR
    SEED["Seeds, sitemaps,<br/>change pings"] --> NORM
    SCHED["Recrawl scheduler<br/>scans URL table"] --> FR
    FR["Frontier shards<br/>priority queues + per-host queues<br/>partitioned by domain"] -->|"lease"| FE["Fetchers<br/>async HTTP, robots and DNS caches"]
    FE -->|"HTTP GET, If-None-Match"| WEB(("The web"))
    FE --> WARC[("Object storage<br/>1 GB WARC files")]
    FE -->|"fetched-pages"| K["Kafka"]
    FE -->|"complete"| FR
    K --> PA["Parser<br/>links, text, canonical"]
    PA --> CD["Content dedup<br/>SHA-256 + SimHash"]
    CD --> IDX["Downstream indexer"]
    PA -->|"outlinks"| NORM["URL normalizer<br/>and trap filters"]
    NORM --> SEEN["Seen check<br/>Bloom + batched merge"]
    SEEN -->|"new URLs"| UT[("URL table")]
    SEEN -->|"new URLs"| FR
    UT --> SCHED
    K --> LG["Link graph batch<br/>importance scores"]
    LG --> UT
```

**Walkthrough.** Frontier shards own hosts and lease due URLs. Fetchers use cached DNS and
robots rules, send a conditional GET, append the response to a WARC buffer flushed to object
storage, publish an event and complete the lease. Parsers extract links and text; content
dedup marks duplicates; outlinks are normalized, trap-filtered and checked against the
seen-set; new URLs go to the URL table and their host's shard. A scheduler re-enqueues known
URLs whose `next_fetch` has arrived; a weekly batch computes link-based importance (the
MapReduce machinery of [`stream_processing/mapreduce.hpp`](../stream_processing/mapreduce.hpp)).

**Critical path: fetching one URL**

```mermaid
sequenceDiagram
    participant F as Fetcher
    participant FR as Frontier shard
    participant H as Host cache
    participant W as Web server
    participant S as WARC buffer and object storage
    participant K as Kafka
    F->>FR: Lease max 200
    FR-->>F: URLs of hosts whose next-allowed time has passed
    F->>H: robots rules and IP for www.example.com
    alt robots older than 24 h
        F->>W: GET /robots.txt
        W-->>F: 200 rules
    end
    F->>W: GET /a/b with If-None-Match etag
    W-->>F: 200 body 96 KB gzip
    F->>S: append record, flush file at 1 GB
    F->>K: fetched-pages event with blob_ref, sha256, simhash
    F->>FR: Complete lease, status 200, fetch 640 ms
    FR->>FR: next allowed for host = now + max of 2 s and 10 x 640 ms
```

## 6. Deep dives

### 6.1 The URL frontier: priority and politeness at once

You need two orders simultaneously: **importance** (fetch the best pages first) and
**politeness** (never hit a host faster than allowed). A single priority queue sorts by
importance and then hammers whichever host owns the top 1,000 URLs.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| One FIFO (BFS) | Fetch in discovery order | Trivial | Impolite (a site's links cluster), no priority | Toy crawlers |
| Priority queue in a database | `SELECT ... ORDER BY priority LIMIT n` | Familiar | Hot index, contention, still impolite | Small crawls |
| **Mercator-style front and back queues** | Front: F priority queues. Back: one FIFO per host. A min-heap of hosts keyed by next-allowed time | Priority and politeness decoupled; O(log hosts) per pop | Custom component; must persist queues | Production crawlers |

**Choice: Mercator queues per frontier shard.** A URL enters a front queue chosen by priority
(importance × expected freshness gain). A back-queue router keeps each active host's URLs in
its own FIFO and refills a back queue from the front queues (biased toward high priority)
when it empties. Fetchers pop the host with the smallest next-allowed time from the heap, take
its next URL, and after `Complete` the host goes back with

```math
t_{\text{next}} = t_{\text{now}} + \max(\text{robots or configured delay},\ c \cdot t_{\text{last fetch}})
```

The textbook heuristic is a gap about **10x the last fetch duration**: a server that slows
down automatically gets fewer requests (adaptive politeness). *Introduction to Information
Retrieval* (Manning et al.) suggests about three times as many back queues as fetcher threads
so threads rarely wait.

**Sizing:** 32 shards, each with ≥ ~1,300 hosts in active rotation (42,000 / 32, from the
11 s per-host cycle of section 2), and negotiated-rate hosts as separate entries with their own
gap. Billions of scheduled URLs at ~100 B are hundreds of GB, so queues live on local NVMe
with only heads in RAM, and offsets are checkpointed so a restart resumes rather than rescans.

### 6.2 URL dedup: normalization, the Bloom filter's real semantics, traps

**Normalize first:** lowercase scheme and host, drop default ports and fragments, resolve
`.`/`..`, normalize percent-encoding, strip tracking parameters (`utm_*`, session ids); after
fetching, honour `rel=canonical` and redirects. Assume ~90% of extracted links are already known.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Exact set in RAM, sharded | 8-byte fingerprints in hash tables | Exact, fast | ~400 GB raw, ~800 GB at 50% load | Small crawls |
| Bloom filter only | "Maybe seen" treated as seen | 60 GB for 50B URLs at 1%; the same few steps at any size | 1% of new URLs dropped, **the same URLs every time** | Breadth crawls tolerant of loss |
| Bloom + random read to confirm | Check the URL table on "maybe" | Exact | ~90% of links are already known: ~170k random reads/s | Rarely |
| Batched sort-merge against disk | Buffer fingerprints, sort, merge with a sorted file | Exact, sequential I/O only | Minutes of delay | Bulk path |
| **Bloom fast path + batched merge** | "Definitely new" enqueued now; "maybe" goes to the batch | Exact, fresh for new URLs, no random I/O | Two paths to operate | Chosen |

**The subtle point:** a Bloom false positive is **deterministic**. If a new URL collides on all
$k$ bits, every rediscovery gets the same "seen" answer for the filter's lifetime; being linked
from many pages does not help. Bloom-only designs must rebuild the filter each cycle **with a
new seed**, so a lost URL gets an independent 1% chance next time ($10^{-4}$ to be lost twice).

**The choice** removes the loss: "definitely new" is always right (no false negatives), so new
URLs are enqueued within seconds; "maybe seen" URLs go to a 5-minute batch. Per shard, a batch
sorts $193{,}000 \times 300 / 32 \approx 1.8\text{M}$ fingerprints and merges them against
$5 \times 10^{10} / 32 \times 8 \text{ B} = 12.5 \text{ GB}$ of sorted fingerprints: a
sequential read of ~42 MB/s per shard. IRLbot's DRUM is the published version of this idea.

**Spider traps** generate infinite URL spaces: calendars, session ids, faceted navigation,
recursive relative links (`/a/a/a/`). Defences: caps on URL length and path depth, detection of
repeating segments, a per-host page budget proportional to importance (an unknown host gets a
few thousand pages until links from elsewhere vouch for it), and per-host parameter
canonicalization learned by comparing SimHashes of pages that differ in one parameter.

### 6.3 Content dedup: exact hashes and SimHash at billions of pages

Mirrors, syndicated articles and pages that differ only in an ad or a timestamp waste index
space and fetch budget. Exact duplicates are a SHA-256 lookup in the content index; near
duplicates need similarity.

**SimHash** ([`probabilistic/minhash.hpp`](../probabilistic/minhash.hpp), `simhash`): one
64-bit fingerprint per page; near-duplicates differ in few bits (Google used Hamming distance
≤ 3). With plain word counts the module measures near-duplicates at most 7 bits apart, 97% within 3,
but unrelated documents only ~12.6 bits apart. Two random 64-bit strings differ in half their bits,
32; pages are closer because they share common words. So **weight every word by its rarity** (idf,
the logarithm of all pages ÷ pages that contain the word): common words then barely vote, and
unrelated pages move to ~31 bits. Freeze the rarity table together with the fingerprint version,
because a new table changes every fingerprint. The problem is the lookup: "is any of 10B
fingerprints within 3 bits of this one?"

**Pigeonhole tables.** Split the 64 bits into blocks; if two fingerprints differ in at most 3
bits, those bits touch at most 3 blocks, so the remaining blocks are identical. Keep copies of
the fingerprint table sorted by different block combinations and probe each for an exact
match on its key:

| Option | How it works | Memory for $N = 10^{10}$ | Work per page (evenly spread keys) | When |
|---|---|---|---|---|
| **4 blocks of 16 bits, 4 tables** | ≥ 1 block identical; key = that block | $4 \times 80 = 320$ GB | $4 \times N/2^{16} \approx 610\text{k}$ candidates, a 4.9 MB sequential scan | RAM-bound budgets |
| 6 blocks, any 3 as key, 20 tables | ≥ 3 blocks identical; $\binom{6}{3} = 20$ ways to choose 3 blocks of 6, so 20 tables keyed by ~32 bits | $20 \times 80 = 1.6$ TB | $20 \times N/2^{32} \approx 47$ candidates | Latency-bound, RAM is cheap |
| Offline batch | Nightly job groups pages by block keys | No serving RAM | Hours of delay | Index-time dedup only |

**The sizing needs the rarity weights.** A 16-bit key has 65,536 values, so $N/2^{16} = 152{,}000$
entries share yours only if unrelated fingerprints look like random bits. With plain counts, 12.6 of
64 bits differ, a chance of 0.2 per bit, so two unrelated pages agree on a whole block with chance
$0.8^{16} = 0.03$: every probe would scan 300 M entries. The price of the weights is a tighter net: 3
bits then mean that only about 1% of a page's weight changed ($64 \arccos(0.99) / \pi = 2.9$ bits, the
angle rule of [`probabilistic`](../probabilistic/) section 10). Even weighted keys are not perfectly
even, so measure the fullest block before you buy RAM.

**Choice: the 4-table layout**, one 80 GB table per 128 GB machine. Each probe scans
$152{,}000 \times 8 \text{ B} \approx 1.2 \text{ MB}$ of contiguous memory; at 3,860 pages/s that is
~4.7 GB/s per machine, well within memory bandwidth even if skew triples it, for ~\$2,900/month
instead of ~\$14,600 for the 20 machines that 1.6 TB of tables needs. Sequential scans are cheap;
RAM is not. Manku et al. (WWW 2007) analyse this tables-versus-probes trade-off. A near-duplicate is
stored but marked `duplicate_of`, not indexed separately, and its outlinks get lower priority.

### 6.4 Recrawl policy: freshness is a budget allocation problem

You can afford ~333M fetches/day for 10B pages. Take a page that changes at random, once a day on
average, and visit it once a day: right after the visit your copy is surely fresh, a day later only
with chance $e^{-1} = 0.37$, and averaged over the day with 0.63. In general, with $\lambda$ changes
per day (a Poisson process) the copy is still fresh after $t$ days with chance $e^{-\lambda t}$;
averaging that over the $I$ days between two visits gives

```math
F(\lambda, I) = \frac{1 - e^{-\lambda I}}{\lambda I} \qquad \lambda = 1/\text{day}: I = 1 \Rightarrow 0.63,\ I = 7 \Rightarrow 0.14 \qquad \lambda = 1/30\text{ days}, I = 7 \Rightarrow 0.89
```

**The counter-intuitive result** (Cho and Garcia-Molina): visiting pages in proportion to how
often they change is *worse* than visiting uniformly. Two pages, $\lambda_1 = 9$/day and
$\lambda_2 = 1$/day, budget 10 visits/day:

| Policy | Visits/day (page 1, page 2) | Freshness page 1 | Freshness page 2 | Average |
|---|---|---|---|---|
| Proportional to change rate | 9, 1 | 0.632 | 0.632 | **0.632** |
| Uniform | 5, 5 | 0.464 | 0.906 | **0.685** |
| Best split (6, 4 gives 0.701 and 8, 2 gives 0.694) | 7, 3 | 0.563 | 0.850 | **0.707** |

Chasing a page that changes 9 times a day buys little; the same visits keep a slower page
almost always fresh. The optimum gives very fast-changing pages *fewer* visits than their
change rate suggests.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Fixed interval | Every page every T days | Simple | Wastes visits on static pages, misses news | Archives |
| Proportional to change rate | Visit as often as it changes | Intuitive | Provably worse average freshness | Avoid |
| **Importance-weighted optimal allocation** | Maximize $\sum_i w_i F(\lambda_i, I_i)$ while $\sum_i 1/I_i$ stays within the visits per day you can afford; at the optimum one more visit gains equally much on every page | Best freshness where it matters | Needs $\lambda$ estimates and weights | Search engines |
| Push-based | Sitemaps `lastmod`, change pings, feeds | No wasted fetches | Only cooperating sites | Always, as an input |

**Choice:** estimate $\lambda_i$ per URL from its fetch history as (changes seen plus $a$) ÷ (days
watched plus $b$), where $a$ and $b$ encode the typical rate of its host and page type (several
changes between two visits look like one, so fast pages are underestimated), weight by importance
(link-based score and traffic), and set `next_fetch` from the optimal interval. **Make each visit
cheap:** `If-None-Match`/`If-Modified-Since` turn an unchanged page into a ~300-byte 304; sitemaps
and change-notification protocols (IndexNow, 2021) turn polling into push for sites that opt in.

### 6.5 Storing pages: the small-object trap

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| One object per page | `PUT pages/{url_fp}/{ts}` | Simple random access | 333M PUTs/day; tiny objects; listing is hopeless | Never at this scale |
| **Packed WARC files** | Append records to ~1 GB files, index `url_fp -> (file, offset, length)` | One PUT per GB; sequential batch reads; standard format | Deleting a record means rewriting a file | Chosen |
| Content-addressed chunks | Store by SHA-256, dedup identical bodies | Exact dups stored once | Extra indirection | Combine with WARC |

**The arithmetic:** at ~\$0.005 per 1,000 PUT requests (approximate S3 Standard list price),
one object per page is 333,000 thousand-request units × \$0.005 ≈ \$1,665 per day, **\~\$50k a
month in request fees alone**. Packed into 1 GB files, 8.3 TB/day is ~8,300 PUTs/day, about
\$1.25 a month: the Haystack lesson of [`blob_storage`](../blob_storage/), decouple the object
from the unit of storage.

Each fetcher writes its own WARC file, compresses each record separately (zstd, so one record
can be range-read) and uploads with a checksum
([`blob_storage/object_store.hpp`](../blob_storage/object_store.hpp)). Only after the upload
succeeds does it publish events and complete leases, so no event points to missing bytes.
Exact duplicates store a pointer; versions older than 30 days move to an infrequent-access tier.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x pages (100B) | URL table (225 TB with replicas), seen-set, frontier disk | More shards via consistent hashing; Bloom fast path per shard stays ~2 GB per 1.5B URLs |
| 10x freshness for news | Recrawl budget | Dedicated news tier: feeds and sitemaps polled every minute, separate frontier priority |
| JavaScript-heavy sites | Raw HTML lacks content | Second-pass rendering queue (follow-up 7) |
| Global latency to hosts | Cross-ocean fetches of 1 s+ | Fetchers in several regions; assign hosts to the region nearest their IPs |

**Multi-region:** a host belongs to exactly one shard in one region, and regional fetchers
lease only from their region's shards. Losing a region pauses its hosts until the shard map
reassigns them; no two shards ever fetch the same host, so there is nothing to reconcile.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | Impact |
|---|---|---|---|
| Fetcher crash | Lease deadlines expire | URLs return to host queues; refetch is idempotent | Minutes of delay for those URLs |
| Frontier shard loss | Health checks | Queue files on replicated disks or rebuilt from the URL table (`next_fetch <= now`); host state reloaded | Its hosts pause minutes |
| Host returns 5xx / timeouts | Per-host error rate | Exponential backoff per host with jitter ([`reliability/resilience.hpp`](../reliability/resilience.hpp)); circuit-breaker the host for hours | That host's freshness only |
| robots.txt returns 5xx (or 404) | Fetch status | 5xx: treat the host as fully disallowed and retry later; 404: everything allowed (RFC 9309) | Host paused / none |
| Sites start returning 429/403 | Per-host and global rates | Increase delays automatically; alert humans when many hosts block you | Coverage drops |
| Parser crashes on a page | Consumer errors | Retry once, then dead-letter topic with the blob_ref ([`messaging`](../messaging/)) | One page |
| Spider trap | Pages per host vs budget, repeating patterns | Budget caps, pattern filters | Wasted fetches bounded |
| Object storage upload fails | PUT errors | Keep the local file and retry; leases stay open until success | Delay |

## 9. Security, privacy and abuse

- **SSRF is the big one:** the crawler fetches attacker-chosen URLs. Block private, loopback,
  link-local and cloud-metadata addresses **after DNS resolution and again at connect time**
  (DNS rebinding), refuse such redirects and non-HTTP schemes, and run fetchers in a segment
  with no route to internal services.
- **Hostile content:** sandboxed parsers with CPU, memory and body-size caps (decompression
  bombs, gigabyte "HTML"); rendering browsers in isolated containers without credentials.
- **Good citizenship:** RFC 9309 robots.txt, identifiable user agent and published IP ranges,
  adaptive delays, a way for owners to request a lower rate.
- **Privacy and legal:** no crawling behind logins; honour removal requests and `noindex` /
  `noarchive` downstream; personal data in stored pages falls under data-protection law.
  Cloaking and link farms are handled by downstream quality scoring and small budgets for
  unvouched hosts.

## 10. Observability and SLOs

| SLI | Target / alert |
|---|---|
| Pages fetched per second, by status class | ≥ 3,800/s sustained; alert on 20% drop |
| Politeness and robots violations (requests closer than a host's delay; disallowed paths fetched) | 0; audited from fetch logs |
| Freshness: share of top-100M pages fetched in the last 24 h | ≥ 99% |
| Frontier lag: age of the oldest due URL per priority class | High priority < 1 h |
| Discovery latency for a canary page linked from a hub page | < 15 min |
| Duplicate rates, trap-budget hits, per-host error rates | Trend dashboards and spike alerts |

## 11. Cost

Approximate on-demand list prices; reserved or spot capacity cuts compute 30–60%.

| Component | Arithmetic | \$/month |
|---|---|---|
| Fetchers | 18 × \$0.68/h (16 vCPU) × 730 | ~8,900 |
| Parsers and dedup workers | 8 × \$0.68/h × 730 | ~4,000 |
| Frontier shards | 32 × \$0.34/h (4 vCPU, ~1 TB NVMe) × 730 | ~7,900 |
| URL table | 50B × 150 B = 7.5 TB × 3 replicas = 22.5 TB → 24 nodes × \$0.69/h × 730 | ~12,100 |
| SimHash tables | 4 × \$1.00/h (128 GB) × 730 | ~2,900 |
| Kafka (events and links, ~25 MB/s) | small cluster | ~3,000 |
| Page store | 500 TB × \$0.023/GB-month | ~11,500 |
| Link-graph batch (weekly) | cluster hours | ~5,000 |
| **Total** | | **~\$55,000** |

Two traps that would dominate if missed: **per-object PUT fees** (~\$50k/month, section 6.5)
and **managed NAT processing** (\~\$0.045/GB list) if fetchers sit in private subnets: at
~40 KB on the wire per page, 333M × 40 KB × 30 ≈ 400 TB/month adds ~\$18k, although transfer
into the cloud is typically free. Give fetchers public addresses in an isolated segment. The
ongoing lever is **not fetching unchanged bytes**: conditional GETs, better change-rate
estimates, push notifications.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | BFS crawler with a queue and a visited set | Politeness, robots.txt, recrawl, dedup | Purpose-driven scope (index vs archive vs ML data); good-citizen contract with site owners; legal and SSRF risks |
| Data & storage | URLs in a DB, pages as files | Reversed-host keys, packed WARC files, Bloom filter | Bloom false-positive permanence and the exact fast-path/batch design; cost of objects vs bytes |
| Scaling | "Add fetchers" | Partition by host, Mercator queues | Shows politeness, not machines, bounds the crawl; big sites need push and conditional fetches |
| Failure handling | Retries | Leases, per-host backoff, trap budgets | Robots.txt status semantics, hostile content, network isolation, degradations that protect third parties first |
| Cost / operability | Absent | Machine count | PUT fees, NAT fees, storage tiers; politeness and freshness SLIs |
| Evolution | Absent | JS rendering, multi-region | Freshness as an optimization problem; raw page store as a platform for several consumers |

**Principal-only insights**

- **The crawl is bounded by other people's servers.** Throughput comes from many slow hosts in
  parallel; the frontier's job is keeping enough distinct hosts due at all times.
- **Understand a sketch's error per item, not on average.** A Bloom false positive hides the
  same URL forever; reseed per cycle or confirm "maybe" answers in batch.
- **Freshness is an allocation problem with a counter-intuitive optimum:** proportional
  revisiting loses to uniform; weight by importance and make every visit a cheap 304.
- **Requests, not bytes, are the hidden storage bill.** Pack small objects.
- **What not to build:** for a one-off training corpus, start from Common Crawl and spend the
  effort on filtering.

## 13. Common mistakes and red flags

- One global BFS queue with no per-host politeness; a visited set in a relational database.
- A Bloom filter without its false-positive consequence (or claiming false negatives).
- No URL normalization, trap defences or robots.txt caching rules.
- One object per page; recrawling on a fixed schedule or proportionally to change rate.
- Ignoring SSRF: the crawler happily fetches `http://169.254.169.254/`.
- Sizing by bandwidth and never mentioning politeness.

## 14. Follow-up questions

1. **How do you crawl a site with 100M pages that allows 10 requests per second?**
   <details><summary>Answer</summary>

   Brute force takes $10^{8}/10 = 10^{7}$ s, about 116 days. Use sitemaps with `lastmod` to
   fetch only changed pages, conditional GETs so unchanged pages cost a 304, change
   notifications where supported, and importance ordering so valuable pages go first.

   </details>

2. **Why partition the frontier by host rather than by URL hash?**
   <details><summary>Answer</summary>

   Politeness, robots.txt, DNS caching, budgets and backoff are per-host decisions; host
   partitioning makes each local to one shard, while URL hashing would need a distributed
   per-host rate limiter. Huge hosts are harmless because politeness caps their rate anyway.

   </details>

3. **A Bloom filter says a brand-new URL was already seen. How likely is that, and what happens?**
   <details><summary>Answer</summary>

   For a never-added URL the filter answers "seen" with probability equal to its false-positive
   rate, 1% at 9.6 bits per URL. The error is deterministic for that URL and filter, so it is
   never fetched while the filter lives. Reseed the filter each cycle (lost twice with
   probability $10^{-4}$) or, as here, send "maybe" answers to an exact batch merge.

   </details>

4. **How do you detect near-duplicate pages at 10B scale?**
   <details><summary>Answer</summary>

   64-bit SimHash per page over rarity-weighted words (plain counts leave unrelated pages only ~12.6
   bits apart and overload the tables), near duplicates within Hamming distance 3, found with
   pigeonhole tables: 4 tables sorted by each 16-bit block (320 GB, scan ~152k entries per table) or
   20 tables keyed by ~32 bits (1.6 TB, ~47 candidates). Exact duplicates are a SHA-256 lookup.

   </details>

5. **What do you do when robots.txt times out?**
   <details><summary>Answer</summary>

   RFC 9309: an unreachable robots.txt (server errors) means assume complete disallow; a 4xx
   means no restrictions. Retry with backoff, keep the last good copy for a bounded time, and
   cache successful results for at most 24 hours.

   </details>

6. **How do you prioritise which URLs to fetch first?**
   <details><summary>Answer</summary>

   Priority = importance (link score, traffic, host reputation) × expected freshness gain
   from the Poisson model. New URLs inherit an importance prior from the linking page. Front
   queues bucket by priority; the back-queue router refills from high buckets first.

   </details>

7. **How would you add JavaScript rendering?**
   <details><summary>Answer</summary>

   A second stage: route pages whose raw HTML lacks content to a headless-browser queue.
   Rendering costs 10–100x the CPU and issues sub-resource fetches that must also obey
   politeness and caching, so budget it per host by importance.

   </details>

8. **How do you guarantee a fetched page is never lost?**
   <details><summary>Answer</summary>

   Append to the local WARC buffer, upload with a checksum, then publish events and complete
   leases. A crash before the upload expires the leases and the URLs are refetched
   (idempotent); events only ever reference stored bytes.

   </details>

9. **The crawler suddenly fetches 5M pages a day from one obscure host. What happened?**
   <details><summary>Answer</summary>

   Almost certainly a spider trap (calendar, session ids, faceted navigation). Per-host budgets
   proportional to importance should cap it; add pattern detection (repeating segments,
   parameter permutations with identical SimHash) and alert on budget overruns.

   </details>

### Variants to practice

1. **The crawl feeds a training corpus: one pass over 50B pages in 30 days, freshness irrelevant, and
   a site that later opts out in robots.txt must be removed from every future export.**

   <details><summary>What changes</summary>

   The recrawl allocation of section 6.4 disappears and the rate becomes
   $5 \times 10^{10} / 2.59 \times 10^{6} \approx 19{,}300$ pages/s, 5x section 2, which by the
   politeness math needs $19{,}300 \times 11 \text{ s} \approx 212{,}000$ hosts in rotation (the
   11 s per-host cycle of section 2), ~6,600 per shard at 32 shards. Near-duplicate removal
   moves from fetch time to an offline corpus-wide MinHash/LSH pass
   ([`probabilistic`](../probabilistic/) section 10), because training cares about duplicates across
   the whole corpus and the pigeonhole tables of 6.3 would need 5x the memory. Retroactive opt-out
   hits the weak spot of packed WARC files (6.5: deleting a record means rewriting a file): keep a
   per-host tombstone list applied at export, plus compaction that rewrites files with many
   tombstoned records. Robots.txt is also checked for AI-specific user-agent tokens, and the
   robots.txt version that allowed each fetch is stored as evidence.

   </details>

2. **A startup builds a vertical search engine over 100 M pages with a \$5,000/month budget.**

   <details><summary>What changes</summary>

   Everything distributed in this doc is sized for 10B pages; at 100 M pages a month the rate is
   $10^{8} / 2.59 \times 10^{6} \approx 39$ pages/s, which one machine fetches. The exact seen-set
   is 100 M x 8 B = 800 MB in RAM, so the Bloom fast path and batched merge of 6.2 go away, and 100
   M x 25 KB = 2.5 TB of compressed pages fits on one disk. The hard problem becomes which 100 M
   pages: a focused crawler scores every discovered link with a topical classifier over anchor text
   and source page, and spends its budget through frontier priority instead of machines
   ([`estimation`](../estimation/)). Politeness, robots.txt and trap defences stay exactly as
   strict, because the sites you load do not care how small you are.

   </details>

3. **The crawler serves a web archive: every version of every page is kept forever and replayable by
   (URL, timestamp).**

   <details><summary>What changes</summary>

   Keeping the latest two versions (500 TB in section 2) becomes ~8.3 TB/day forever, ~3 PB a year,
   so unchanged captures must not be stored twice: when the payload hash matches the previous
   capture, write a WARC revisit record that points to the earlier payload instead of the bytes.
   Replay needs a capture index sorted by reversed-host URL then timestamp (the CDX index of the
   Wayback Machine, the same key order as the URL table of section 4), so "closest capture to t" is
   one range scan. Old WARC files move down storage tiers ([`blob_storage`](../blob_storage/)
   section 13), and the recrawl objective changes from freshness to capturing changes. Removal
   becomes a policy action handled by access exclusion, not by rewriting immutable files.

   </details>

4. **Politeness is redefined per IP address: a shared-hosting provider serves 1 M hosts from 50 IPs
   and allows 20 requests/s per IP.**

   <details><summary>What changes</summary>

   The frontier is partitioned by registered domain (section 4) and politeness is per host (6.1), so
   this provider's 20,000 hosts per IP would each get a request as often as every 2 s (the floor for a fast server): up to 10,000 requests/s per IP.
   The Mercator heap must be keyed by resolved IP (or /24 or ASN) with hosts as sub-queues, and
   because one IP's hosts are spread over many domain shards, either shard by resolved IP (re-homing
   hosts when DNS changes) or add a shared per-IP token bucket that every shard consults
   ([`reliability`](../reliability/) section 9). DNS resolution moves to enqueue time, since the
   scheduler needs the IP to decide politeness, and DNS TTLs make that mapping a moving target. The
   42,000 hosts in rotation of section 2 become a count of distinct IPs, and shared hosting packs
   many hosts onto few IPs, so the achievable rate for that slice of the web drops sharply.

   </details>

## 15. Real-world references

- **Heydon and Najork, *Mercator: A Scalable, Extensible Web Crawler* (World Wide Web
  journal, 1999):** front and back queues, politeness, URL-seen tests (section 6.1).
- **Brin and Page, *The Anatomy of a Large-Scale Hypertextual Web Search Engine* (WWW 1998):**
  URL servers feeding distributed crawlers and a compressed page repository.
- **Lee, Leonard, Wang and Loguinov, *IRLbot: Scaling to 6 Billion Pages and Beyond*
  (WWW 2008):** DRUM batched URL-seen checks, spam-aware budgets.
- **Boldi, Codenotti, Santini and Vigna, *UbiCrawler* (Software: Practice and Experience,
  2004):** consistent hashing to assign hosts to crawler agents.
- **Manku, Jain and Das Sarma, *Detecting Near-Duplicates for Web Crawling* (WWW 2007);
  Broder, *On the resemblance and containment of documents* (1997):** SimHash tables and
  MinHash, built in [`probabilistic/minhash.hpp`](../probabilistic/minhash.hpp).
- **Cho and Garcia-Molina, *Synchronizing a Database to Improve Freshness* (SIGMOD 2000);
  *Effective Page Refresh Policies for Web Crawlers* (ACM TODS 2003):** the freshness model of
  section 6.4.
- **Chang et al., *Bigtable* (OSDI 2006):** the webtable with reversed-URL row keys.
- **IETF RFC 9309, *Robots Exclusion Protocol* (2022):** robots.txt caching and error rules.
- **Common Crawl** (public crawls distributed as WARC files) and the **Internet Archive's
  Heritrix** crawler: the open-data and open-source reference points.

Related designs: [22-search-engine.md](22-search-engine.md) (what consumes the crawl),
[15-distributed-message-queue.md](15-distributed-message-queue.md),
[02-rate-limiter.md](02-rate-limiter.md) (politeness is rate limiting you impose on yourself).
