# Design a URL shortener (TinyURL / bit.ly)

> **Asked at:** almost everywhere (Google, Meta, Amazon, Microsoft, Uber; a warm-up at Stripe and startups): a senior screen at its simplest, a staff+ conversation once abuse, cost and multi-region enter · **Difficulty:** ★☆☆ · **Time:** 45–60 min
> **Concepts:** [`estimation`](../estimation/), [`api_design`](../api_design/), [`partitioning`](../partitioning/), [`caching`](../caching/), [`networking`](../networking/), [`probabilistic`](../probabilistic/), [`stream_processing`](../stream_processing/), [`reliability`](../reliability/)
> **Prerequisite reading:** [`estimation/`](../estimation/) section 4 (the recipe), [`partitioning/`](../partitioning/) section 12 (IDs), [`caching/`](../caching/) sections 8–11 (invalidation, stampedes, hot keys)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Everyone gets the map from 7 characters to a URL right. The signal is in the rest: minting codes
without a bottleneck or a guessable sequence, treating a redirect as a decades-long promise, a
viral link on one cache shard, click analytics that is 40x the data of the links, and a CDN bill
that can exceed everything else combined.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify scale, aliases, expiry, analytics, redirect type, private links, regions | Real requirements (availability, takedown, analytics), not a hash map |
| 5–10 | Estimates: QPS, 10-year storage, code space, click-log volume | 7 characters suffice; reads are 100x writes; analytics dominates bytes |
| 10–15 | API: create, redirect, stats; status codes; idempotency | 301 vs 302 chosen deliberately |
| 15–20 | Data model and store | KV access pattern, partition key, no joins |
| 20–30 | High-level design: redirect, create and analytics paths | Separate read and write paths; caches where the load is |
| 30–45 | Deep dives: code minting, redirect semantics, hot links, analytics | Options compared with numbers, a choice and its cost |
| 45–55 | 10x/100x, multi-region, failures, abuse, cost | Read-after-create across regions, takedowns, the CDN bill |
| 55–60 | Wrap-up | What you build first, what you would revisit |

## 1. Clarify the problem

Questions, and why each changes the design: **volume** of creates and clicks (code length,
storage, fleet); **custom aliases** (a shared uniqueness check); **expiry, edits, deletes**
(immutable mappings cache forever, mutable ones need invalidation); **which analytics, how fresh**
(the largest pipeline in the system); **must links be unguessable** (dense short codes are
enumerable); **regions** (read-after-create, latency of the extra hop); **anonymous creation**
(abuse is the main operating cost of a public shortener).

**Functional requirements.** Create a short link (optional alias and expiry); redirect
`GET /{code}`; owners list, disable and delete links; the platform takes down abusive links;
per-link clicks by hour, top referrers and countries, approximate uniques, within ~1 minute.

**Non-functional requirements.**

| Property | Target | Why |
|---|---|---|
| Redirect latency | p99 < 10 ms (99 of 100 requests are faster), server-side in region (the rare cross-region read of a seconds-old link, section 7, is ~70–80 ms and budgeted separately) | The redirect is pure overhead before the real page |
| Redirect availability | 99.99% (52.6 min/year) | An outage breaks every link ever printed or emailed |
| Create availability | 99.9% | Can degrade without breaking existing links |
| Durability and integrity | An acknowledged link is never lost, never points elsewhere | Silent remapping is the unforgivable bug (and a phishing vector) |
| Consistency | Read-after-create for the creator; everyone within ~1 s | Creators click their link at once, often on another device |
| Takedown | Our servers stop redirecting a disabled link within 60 s in every region (seconds in practice); browsers that cached it stop within 60 s more (`max-age`, section 6.2) | Phishing does its damage in minutes |
| Analytics | ~1 minute fresh; click counts ±0.1%, uniques ~1% (HyperLogLog) | A product feature, not billing |

**Out of scope:** link-in-bio pages, QR codes, A/B routing, billing, the analytics UI.

## 2. Back-of-the-envelope estimates

Assumptions: **100 M new links/day**, **100 clicks per link created** (10 B redirects/day), daily
peak 3x average, links kept **forever** (plan 10 years), long URL ~100 B (cap 2 KB).

- **Writes:** a day has 86,400 s, so $100 \times 10^6 / 86{,}400 = 1{,}157$/s average, x3 =
  **3,500/s peak** (bulk imports: ~12,000/s for minutes).
- **Reads:** $10 \times 10^9 / 86{,}400 = 115{,}741$/s average, x3 = **350,000/s peak**; one viral link alone can take tens of thousands per second.
- **Code space:** $100 \times 10^6 \times 365 = 36.5 \times 10^9$ links/year, $3.65 \times 10^{11}$ in 10 years.

| Length (base62) | Codes | Years at 36.5 B/year | Fill after 10 years |
|---|---|---|---|
| 6 | $62^6 = 5.7 \times 10^{10}$ | 1.6 | full |
| 7 | $62^7 = 3.5 \times 10^{12}$ | 96 | 10.4% |
| 8 | $62^8 = 2.2 \times 10^{14}$ | ~6,000 | 0.17% |

Seven characters carry $7 \log_2 62 = 41.7$ bits: $62^7 \approx 2^{41.7}$, as many cases as 41.7
yes/no answers can tell apart. A 40-bit counter (section 6.1) gives
$2^{40} = 1.1 \times 10^{12}$ codes, i.e. $1.1 \times 10^{12} / 36.5 \times 10^9 = 30$ years.

- **Link storage:** a row is ~200 B (code, URL, owner, timestamps, status, URL hash); with engine overhead and the owner index budget 500 B: $10^8 \times 500\ \text{B} = 50$ GB/day $= 18.3$ TB/year, **55 TB/year with 3 replicas**, 550 TB after 10 years.
- **Redirect bandwidth:** a 302 is ~500 B: $350{,}000 \times 500\ \text{B} = 175$ MB/s, times 8 bits
  per byte $= 1.4$ Gb/s at peak. Trivial.
- **Click events:** ~200 B each (code, time, IP prefix, UA class, referrer, country): $10^{10} \times 200\ \text{B} = 2$ TB/day $= 730$ TB/year, **40x the link data**.
- **Cache (the hit ratio follows from the sizing):** clicks are Zipf over links (the $k$-th most
  popular link gets a share proportional to $1/k^{0.86}$) and skewed to recent ones. Assume ~90% of clicks
  go to links created in the last 30 days ($3 \times 10^9$ links) and, within those, the top 20% get
  ~80% of the clicks (80/20). Caching that top 20% costs
  $0.2 \times 3 \times 10^9 \times 300\ \text{B} = 180$ GB and hits $0.9 \times 0.8 = 0.72$ of
  requests (of 100 clicks, 90 go to recent links and 72 of those to the cached fifth); the
  in-process L1 (section 6.3) and the older links that are still hot (LRU keeps what is requested,
  not what is new) lift that to **~75%**. Doubling the cache to 360 GB (the top 40%) adds little.
  Under this skew the top share $p$ of the links takes about $p^{1-0.86} = p^{0.14}$ of the clicks
  (check: $0.2^{0.14} = 0.8$), so the top 40% take $0.4^{0.14} = 0.88$ of the recent clicks and
  $0.9 \times 0.88 = 0.79$ of all: only ~5 points more.
- **Deployment: three regions from year 1.** A 99.99% redirect target for links printed on paper,
  and a redirect hop whose cost is network RTT rather than server time (section 6.2), rule out one
  region. Size each region for the global peak divided by the regions that survive one regional
  failure: $350{,}000 / 2$ = **175,000 redirects/s per region** (~117,000 on a normal day).
- **Redirect servers** (per region, `servers_needed` in
  [`estimation/estimate.hpp`](../estimation/estimate.hpp)): 20,000 redirects/s per instance on the hit
  path, at most 70% busy, is 14,000/s: $\lceil 175{,}000 / 14{,}000 \rceil = 13$ (rounded up), plus
  two spares (N+2) = **15 per region** (5 per zone), **45 in total**. **Capacity policy, named:**
  policy A (keep the SLO-safe utilization after losing a failure domain, the `z/(z-1)` rule of
  [`estimation`](../estimation/) `servers_needed` and [`principal`](../principal/) section 11)
  applied to *regions*. With $z$ regions sharing the peak $P$, losing one leaves $P/(z-1)$ for each
  survivor, so you buy $z/(z-1)$ times the peak: $3/(3-1) = 1.5$, which is exactly the "global peak
  ÷ 2" above; zones get no extra factor because that region-loss headroom already covers them: on a
  normal day a zone loss leaves 10 instances carrying 117,000/s at 58%. The double failure, a region
  loss *plus* a zone loss, runs 175,000/s on 10 instances at 88%: policy B's emergency-utilization
  territory (slightly above its ~85% guideline), accepted for an incident rather than buying 2 more
  instances per region.
- **Cache nodes** (per region): 180 GB / 64 GB = 3 for memory; 175,000 gets/s at 70,000 per node = 3 for throughput; x2 replicas = **6 per region, 18 in total**.
- **Link store** (per region, a full copy each): misses are ~25% of 175,000 = **~44,000 reads/s** at the design peak (~29,000 normally) plus 3,500 writes/s. At ~5,000 point reads/s per node (the database node of the [`caching/`](../caching/) section 12 cost model) that is 9 nodes, but **storage drives node count**: 55 TB/year at ~4 TB usable per node = **14 nodes per region in year 1** (42 in total), +14 per region per year, and those serve ~70,000 reads/s. So the cache is sized for latency and the hot set, not to relieve the store: a bigger cache saves no store node while bytes, not reads, set the store's size.

**So what.** Seven characters last decades: don't debate 6 vs 8. Minting at 3,500/s is easy: no
Snowflake service needed. The redirect path is read-heavy and cacheable, so the design centres on
caches and hot keys. The store is storage-bound, not QPS-bound. Analytics is the biggest pipeline
by bytes and must never sit on the redirect path.

## 3. API design

Browsers follow redirects unauthenticated; API clients create links with API keys or OAuth and
are rate-limited per key ([`02-rate-limiter.md`](02-rate-limiter.md)).

```http
POST /v1/links
Authorization: Bearer <token>
Idempotency-Key: 6f1c2b2e-0c55-4a8e-9d0e-6c3c1b7a9f10

{"long_url": "https://example.com/spring/catalog?utm_source=newsletter",
 "custom_alias": null, "expires_at": "2027-06-01T00:00:00Z"}

201 Created
{"code": "Fh9xK2a", "short_url": "https://sho.rt/Fh9xK2a",
 "long_url": "https://example.com/spring/catalog?utm_source=newsletter",
 "created_at": "2026-11-18T12:00:00Z", "expires_at": "2027-06-01T00:00:00Z", "status": "active"}
```

- **Idempotency:** a retried create must not mint a second code. The key and a body fingerprint
  are kept 24 h: a retry replays the stored 201, a concurrent duplicate gets 409, the same key
  with a different body 422 (the middleware in [`api_design/idempotency.hpp`](../api_design/idempotency.hpp)).
- **Errors:** 400 invalid URL, non-http(s), over 2 KB, or pointing at a shortener (loops); 403
  blocklisted destination; 409 alias taken; 429 with `Retry-After`.
- **Dedupe** of the same URL by the same owner is opt-in (`"dedupe": true`): separate campaigns
  for one URL want separate analytics.

```http
GET /Fh9xK2a                      Host: sho.rt
302 Found
Location: https://example.com/spring/catalog?utm_source=newsletter
Cache-Control: private, max-age=60
```

404 for a code that never existed, 410 for expired or deleted, 451 for legal takedowns, a warning
interstitial (200 + HTML) for suspicious-but-unconfirmed destinations.

| Endpoint | Purpose | Notes |
|---|---|---|
| `GET /v1/links?page_size=50&page_token=...` | Owner's links, newest first | Opaque keyset cursor on `(created_at, code)`, never offset ([`api_design/pagination.hpp`](../api_design/pagination.hpp)) |
| `PATCH /v1/links/{code}` | Disable, change expiry | `If-Match` ETag ([`api_design/etag.hpp`](../api_design/etag.hpp)); destination edits disallowed by default (section 9) |
| `DELETE /v1/links/{code}` | Delete | Tombstoned; a code is never reissued |
| `GET /v1/links/{code}/stats?from=&to=&granularity=hour` | Clicks, referrers, countries, uniques | From pre-aggregated tables |

## 4. Data model and storage choice

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Resolve code → URL | 350,000/s globally, ≤ 175,000/s per region (~25% reach the store: ≤ 44,000/s per region) | `code` | L1 → cache → link store |
| Create (insert if absent) | 3,500/s | `code` | Link store, conditional put |
| List my links, newest first | ~100/s | `(owner_id, created_at desc)` | Owner index |
| Allocate a counter block | < 1/s | single row | etcd / consensus-backed row |
| Record a click | 350,000/s | append | Kafka, keyed by code |
| Read stats | ~1,000/s | `(code, hour)` | Aggregates table |

```text
links            PK code (hash-partitioned)
  code string(7 generated | 8-30 alias), long_url string (encrypted at rest), owner_id int64,
  created_at int64, expires_at int64?, status enum(active|disabled|deleted|takedown),
  version int64 (bumped on every change), url_hash bytes(16), home_region int8
links_by_owner   PK (owner_id), clustering (created_at desc, code)   -- async from CDC
dedupe           PK (owner_id, url_hash) -> code
id_blocks        one row: next_block int64, per-region block ranges
clicks_hourly    PK (code), clustering (hour): clicks, uniques_hll (sparse), top_referrers, top_countries
```

**Which store.** Every hot access is a point lookup by `code`: a partitioned KV or wide-column
store (DynamoDB, Cassandra/ScyllaDB, Bigtable) or sharded MySQL/PostgreSQL. You need a
**conditional put** (per-key linearizable) for uniqueness, not joins or multi-row transactions.
**Hash-partition by `code`**: aliases would otherwise cluster on prefixes, and you never
range-scan codes. `links_by_owner` is a global secondary index fed by the change stream (seconds
of lag are fine; [`partitioning/secondary_index.hpp`](../partitioning/secondary_index.hpp)). Raw
clicks live in Kafka and object storage; only aggregates live in a database.

## 5. High-level design

```mermaid
flowchart LR
    U["Browser"] --> DNS["GeoDNS or anycast<br/>nearest region"]
    DNS --> LB["L7 load balancer<br/>TLS termination"]
    LB --> RS["Redirect service<br/>stateless + in-process L1"]
    RS --> CC["Cache cluster<br/>code to URL, tombstones"]
    CC -. "miss" .-> LS[("Link store<br/>hash-partitioned by code")]
    RS -- "click events, async batches" --> K["Kafka: clicks"]
    API["API client"] --> GW["API gateway<br/>auth + rate limits"]
    GW --> WS["Link service"]
    WS --> AL["Block allocator<br/>etcd row"]
    WS --> SAFE["URL safety checks"]
    WS --> LS
    LS -- "change stream" --> CDC["CDC consumer"]
    CDC -- "versioned delete" --> CC
    CDC --> IDX[("links_by_owner")]
    K --> AGG["Stream aggregator<br/>1-min event-time windows"]
    AGG --> ST[("clicks_hourly")]
    K --> LAKE[("Object storage<br/>raw clicks, Parquet")]
```

- **Redirect service** (stateless): validate the code, then L1 (hot codes, 1–5 s TTL), cache,
  store. Click events are buffered and flushed to Kafka; if Kafka is slow they are dropped and
  counted, never allowed to slow a redirect.
- **Cache cluster:** cache-aside, `(long_url, status, version)` plus negative entries;
  invalidated from the store's change stream, so a crashed writer cannot skip it.
- **Link service:** validates and safety-checks the URL, mints a code from a leased counter
  block, conditional put. **Analytics:** a stream job aggregates per (code, minute).

```mermaid
sequenceDiagram
    participant B as Browser
    participant R as Redirect service
    participant C as Cache cluster
    participant S as Link store
    participant K as Kafka
    B->>R: GET /Fh9xK2a
    R->>R: decode, invert permutation, reject if above high-water mark
    R->>R: L1 lookup misses
    R->>C: get Fh9xK2a
    C-->>R: miss, lease token 17
    R->>S: read Fh9xK2a
    S-->>R: long_url, active, version 3
    R->>C: set Fh9xK2a version 3 with lease 17, TTL 24h jittered
    R-->>B: 302 Location long_url, private max-age 60
    R--)K: click event, batched
```

The create path is short: idempotency check, URL validation and safety check, take the next
counter from the local block (a CAS on the allocator row only when the block is exhausted),
permute and encode it, conditional put, 201.

## 6. Deep dives

### 6.1 Minting codes: unique, short, not sequential, no bottleneck

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Hash of the URL | Base62 of 42 bits of SHA-256(url); on collision, salt and rehash | Natural dedupe, stateless | Two owners share a code; collisions grow with fill | Dedupe is the product |
| Random code | 7 random chars, conditional put, retry on conflict | Stateless | $1/(1-f)$ attempts at fill $f$; read-modify-write per create | Low write rates |
| Single counter | One DB sequence, base62 | Compact | Hot row; sequential codes leak volume and enumerate | Prototypes |
| Block allocation | Instances lease 10,000 counter values at a time from a consensus-backed row | One coordination op per 10,000 creates | Sequential unless scrambled | High write rates |
| **Blocks + keyed permutation** | Counter → keyed Feistel bijection → base62 | No collisions or retries, random-looking, **decodable** | A secret key to protect; obfuscation, not secrecy | **Our choice** |

Snowflake-style IDs ([`04-unique-id-generator.md`](04-unique-id-generator.md)) need no central
row but are 63 bits, i.e. 11 base62 characters: too long for a shortener.

**Why not hashes or random codes?** Hashes cut to 42 bits collide long before the space is full:
$n$ links make about $n^2/2$ pairs, each equal with chance $2^{-42}$, so one year
($n = 3.65 \times 10^{10}$) already gives $1.5 \times 10^8$ colliding pairs (the birthday problem).
A random code is free with chance $1-f$ when a fraction $f$ is taken, so it needs $1/(1-f)$ tries
on average: 1.11 at 10% full, 2 at half full.

**Numbers.** Block allocation is Flickr's ticket server, batched (`TicketServer` in
[`partitioning/ids.hpp`](../partitioning/ids.hpp)). With 20 link-service instances at 3,500
creates/s, each burns a 10,000 block every $10{,}000/175 = 57$ s and the allocator sees
$3{,}500/10{,}000 = 0.35$ CAS/s. Losing every instance at once wastes $20 \times 10{,}000 = 200{,}000$
codes of $1.1 \times 10^{12}$. Each instance prefetches its next block, so an allocator outage is
invisible for minutes.

The permutation is a 4-round Feistel network on two 20-bit halves. It is a bijection (one-to-one:
no two counters share a code) on $[0, 2^{40})$ whatever the round function $f$. One round turns the
halves $(L, R)$ into $(R, L \oplus f(R))$, where $\oplus$ is XOR (`^` in the code); to undo it,
compute $f(R)$ again and XOR once more, because $x \oplus y \oplus y = x$. So $f$ itself is never
inverted. And $2^{40} \lt 62^7$, so every code is exactly 7 chars:

```cpp
const std::string ALPHABET = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
constexpr int HALF = 20;
constexpr std::uint64_t MASK = (1u << HALF) - 1;  // the low 20 bits

// f: any keyed function will do, because undoing a round never needs its inverse.
// (hmac, sha256 and from_be are in common/hash.hpp.)
std::uint64_t mix(std::uint64_t right, int round, const std::string& key) {
    const std::string mac = hmac(sha256, key, std::to_string(round) + ":" + std::to_string(right));
    return from_be(mac.substr(0, 4)) & MASK;      // first 4 bytes as a number, cut to 20 bits
}

std::uint64_t permute(std::uint64_t n, const std::string& key) {  // one-to-one on [0, 2^40)
    std::uint64_t left = n >> HALF, right = n & MASK;
    for (int round = 0; round < 4; ++round) {
        const std::uint64_t mixed = left ^ mix(right, round, key);
        left = right;
        right = mixed;
    }
    return left << HALF | right;
}

std::string encode(std::uint64_t n) {             // base 62, always 7 characters
    std::string code(7, '0');
    for (int i = 6; i >= 0; --i, n /= 62) code[i] = ALPHABET[n % 62];
    return code;
}
```

With the key `k`, counters 0, 1, 2 become `32lZxcO`, `FhgFoR7`, `38TeeZ6`. Invertibility gives the
redirect service a **free validity filter**: decode, invert, and if the counter is at or above the
allocated high-water mark (or the string decodes to $\ge 2^{40}$), answer 404 without a cache or
store read. Only $2^{40}/62^7 = 0.31$ of all 7-char strings decode into range, and after year 1 only
$36.5 \times 10^9 / 2^{40} = 0.033$ of the range is allocated. A random probe passes both tests with
chance $0.31 \times 0.033 = 0.01$, so **99% of random probes are rejected in memory.** Custom
aliases must be 8+ characters or contain `-`, so every 7-char base62 string belongs to the generator
and the filter stays exact.

**What it does not give you: secrecy.** After one year, $36.5 \times 10^9$ of the
$3.5 \times 10^{12}$ 7-char strings are live links (the same 1%), so a botnet probing 1,000 random
codes/s finds ~10 live links/s *whatever* the generation scheme. Short codes are public (section 9).

### 6.2 Redirect semantics: 301 vs 302, browsers, CDNs, takedowns

The status code decides who may cache the mapping, and so how fast a takedown works and how many
clicks you see.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| 301 | Cacheable by default; browsers may keep it indefinitely | Repeat clicks never reach you | Lost analytics; **no takedown** for users who cached it | Trusted owner opts in |
| 302, uncached | Every click reaches you | Full analytics, instant takedown | A round trip per click | Small fleets |
| **302 + `private, max-age=60`** | Browser reuses it for 60 s | Takedown bounded at 60 s; double clicks absorbed | Repeat clicks within 60 s uncounted | **Default** |
| 302 via CDN (`s-maxage`) | PoPs cache hot redirects; analytics from CDN logs | Absorbs viral spikes; DDoS shield | Per-request pricing (section 11); purges for takedown | Committed CDN contracts |

**The hop's latency is network.** A cold HTTPS request to the short domain costs DNS, then TCP
(1 RTT), TLS 1.3 (1 RTT) and the request (1 RTT) before the browser starts on the destination
(`request_timeline.hpp` in [`networking/`](../networking/)): ~180 ms plus DNS at a 60 ms RTT, ~45 ms
at 15 ms. Cutting server time from 5 ms to 2 ms is invisible next to that, so **regional presence
beats server speed**: 3–5 regions behind GeoDNS or anycast, TLS resumption, HTTP/2.

**Edge hit ratio.** Take one click per minute at a PoP and a 60 s TTL: each fetched copy serves
about one more click before it expires, so one miss is followed by one hit, 50%. In general, with
random arrivals at $\lambda$ clicks/s and TTL $T$, each miss is followed by about $\lambda T$ hits, so
the hit probability is $\lambda T / (1 + \lambda T)$ (`cdn.hpp` in [`networking/`](../networking/)):
99.8% for a link at 10 clicks/s per PoP and $T = 60$ s. The long tail never hits at the edge, but
the long tail is not the load.

**Choice:** 302 with a 60 s private max-age from our own regional fleets; 301 only as an opt-in
for trusted accounts. Takedown latency = 60 s browser TTL + sub-second CDC invalidation.

### 6.3 Hot links: a viral code on one shard

Uniform codes balance **keys**, not **load**: a link at 50,000 clicks/s is one key on one cache
shard. [`caching/hot_keys.hpp`](../caching/hot_keys.hpp) measures the effect on a Zipf workload: the
shard owning the top key runs at 3.03x mean load; an in-process L1 (100 entries, 1 s TTL, 50 app
servers) absorbs 44% of all reads and brings max/mean to 1.25.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Bigger cache nodes | Scale the hot shard up | Simple | One key is still one NIC and one core | Never alone |
| **In-process L1** | Each redirect server keeps the hottest ~10,000 codes for 1–5 s | 50,000 clicks/s → 45 servers / 5 s = **9 cache reads/s** | Up to 5 s staleness after a takedown (covered by the blocklist below) | **Always**: mappings almost never change |
| Hot-key replication | `code#0..#7` on 8 shards, read a random copy | 8x spread | Every invalidation touches 8 copies | If L1 is not enough |
| **Coalescing + leases** | Concurrent misses share one fetch per server; the cache grants one fill lease per key | One store read per server, one fill fleet-wide | Waiters see the fetch latency | **Always** |

**Stampede numbers.** A missing hot entry produces $1 + \lambda\delta$ store reads
([`caching/stampede.hpp`](../caching/stampede.hpp)): the first miss, plus the $\lambda\delta$ clicks
that arrive while the entry is being refilled ($\lambda$ = clicks/s on this link, $\delta$ = refill
time). That is 1,001 for $\lambda = 50{,}000$/s and $\delta = 20$ ms. Singleflight + leases make it
one. TTLs are long (24 h, jittered ±20%) because the mapping is immutable: the cache is invalidated
by events, not time.

**Penetration.** The validity filter rejects 99% of random probes; negative entries (60 s,
deleted on create) handle the rest. A Bloom filter of all codes at 10 bits/code (~1% false positives,
[`probabilistic/bloom.hpp`](../probabilistic/bloom.hpp)) would be
$36.5 \times 10^9 \times 10 / 8 = 46$ GB after a year and 456 GB after ten: too big for every server.

**Takedowns vs the stale-set race.** A reader that fetched the row before a disable and fills the
cache after the invalidation resurrects the link: of the 10 ways to interleave a reader's 3 steps
with a writer's 2, one ends badly ([`caching/races.hpp`](../caching/races.hpp)). Cache entries carry
`version`, invalidation leaves a versioned tombstone, and older fills are rejected (CAS in
memcached, Lua in Redis). Takedowns are also broadcast as a small blocked-codes set that every
redirect server checks first, bounding takedown latency independently of any cache layer.

### 6.4 Click analytics at 350,000 events per second

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Counter in the link row | `clicks = clicks + 1` per redirect (or Redis `INCR`) | Consistent, simple | Viral link = one hot key at 50,000 writes/s; the redirect waits on a write | Small systems only |
| **Kafka + stream aggregation** | Fire-and-forget event; 1-min event-time windows per code; idempotent upserts | Nothing synchronous on the redirect; replayable; pre-aggregates hot links | A pipeline to run; ~1 min freshness | **Our choice** |
| Batch over LB/CDN logs | Hourly jobs | Cheapest | Hours late | Recounts, audits |

Redirect servers batch events (100 ms or 1,000 events) and, for hot codes, pre-aggregate
(`code, minute, count = 812`), which also defuses the hot Kafka partition. Windows use **event
time** with a watermark of seconds and minutes of allowed lateness
([`stream_processing/stream.hpp`](../stream_processing/stream.hpp)). Delivery is at-least-once, and
the sink upserts `(code, minute)` rows keyed by window, so a replay overwrites rather than
double-counts. **Uniques**: a HyperLogLog per (code, day), sparse for the many low-traffic links,
dense for popular ones (16,384 registers of 6 bits = 12 KB; the standard error is
$1.04/\sqrt{16{,}384}$ = 0.81%, so about 2 of 3 counts are that close to the truth), mergeable into
weeks ([`probabilistic/hll.hpp`](../probabilistic/hll.hpp)). **Bots** (link unfurlers, email security
scanners that pre-click every link) are a large share of clicks: classify and count them separately.
Raw events (730 TB/year) compress ~5–10x as Parquet; keep 30–90 days raw and the aggregates forever.

## 7. Scaling and evolution

**10x (1 B links/day, 3.5 M redirects/s peak).** The 40-bit counter lasts 3 years: move new codes to
8 characters (a 47-bit permutation, $2^{47} \lt 62^8$; 47 bits do not split into two equal halves, so
permute 48 bits and repeat until the result is below $2^{47}$); old codes keep working because codes
are variable-length by design. The store grows 183 TB/year (550 TB with 3 replicas): tier links with
no clicks in 12 months to cheaper storage. Pre-aggregate clicks per code per second in each server
before producing. Add regions before servers: user latency is network-bound.

**100x.** Creates reach ~116,000/s average and 350,000/s peak, yet minting stays cheap: 35 CAS/s
on the allocator with 10,000-value blocks (raise the block size, or give each region its own
allocator row). Redirects (35 M/s peak) become an edge problem: hot codes in an edge KV, the long
tail from regional origins. Sample raw click logs for free links, exact counts for paid tiers.

**Multi-region read-after-create.** Links are written in the creator's home region and replicated
asynchronously (typically < 1 s). A click elsewhere before replication would 404, and a negative
cache entry would make it stick. Fix: counter blocks are allocated per region, so the code itself
tells the redirect service its **home region**; on a miss it reads from the home region (one
cross-region RTT, only for brand-new links) before answering 404 or negative-caching. Aliases use
a synchronous cross-region conditional put (they are rare).

**Roadmap.** Year 1: three regions with local reads and homed writes (the deployment sized in
section 2). Year 2: edge caching for viral codes and cold tiering of links unclicked for a year.
Later: 8-character codes when the 40-bit counter nears exhaustion (~30 years at today's rate, ~3
at 10x). Only the code format is irreversible, so decide it on day 1.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Cache node down | Client errors | Consistent hashing moves only its keys; L1 absorbs hot links; store sized for 2x miss load | Slightly slower redirects |
| Cache cluster cold (bad deploy, flush) | Hit-ratio alarm | Rolling restarts with warm-up; store admission control; cold-cache load test before release ([`caching/`](../caching/) section 10) | Higher latency, not errors |
| Store partition unavailable | Per-partition errors | Serve from cache (24 h TTL) and L1 | Old links work; uncached ones fail |
| Allocator (etcd) down | CAS errors | Current + prefetched block cover minutes | None |
| Kafka slow or down | Producer buffer depth | Drop and count events, never block; backfill from LB logs | Analytics gap only |
| Region down | Probes, error rate | GeoDNS/anycast shift; the two surviving regions are sized for the global peak (section 2); replicated links serve elsewhere | Links from that region's last second 404 until recovery |
| Bad redirect deploy | Canary SLO burn | Progressive rollout, auto-rollback ([`reliability/`](../reliability/) section 13) | Canary slice only |
| Permutation key lost | KMS decrypt fails at startup; the filter cannot load | Key in a KMS with backups, versioned per block; on loss, disable the filter for that key version (negative caching and per-IP 404 limits carry the probes) and mint new blocks under a new key version (the conditional put catches any collision) | Existing links keep working: a redirect looks up the code string itself, so only minting and the validity filter under that key version are affected |
| Malicious link goes viral | Reports, scanners | Blocked-codes broadcast + versioned tombstone; 60 s browser TTL | Warning page within ~1 minute |

## 9. Security, privacy and abuse

- **Phishing and malware are the main operating load.** Check destinations at creation against
  blocklists and reputation services (e.g. Google Safe Browsing), rescan asynchronously (a URL
  can turn bad later), and take down fast. **No destination edits by default**: a benign link
  that collects clicks and is then repointed is a classic bait-and-switch.
- **Creation abuse:** per-key and per-IP limits, stricter for anonymous users, CAPTCHA or proof
  of work for anonymous bursts.
- **Enumeration:** dense codes are public (section 6.1). Private links need 12+ random characters
  (71+ bits) or authentication at the destination. Rate-limit 404s per IP/ASN: scanners hit far
  more 404s than humans.
- **Loops and chains:** reject destinations on your own and other known shortener domains.
- **Privacy:** long URLs carry tokens and personal data (reset links, signed URLs). Encrypt
  `long_url` at rest, never log it in analytics (store host and path class), truncate IPs,
  partition raw data by day so retention deletes are cheap.

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Redirect success (non-5xx, correct target; 404 for unknown codes counts as success) | 99.99% / 28 days, at the LB |
| Redirect latency at the LB, per path (L1, cache, store) | p99 < 10 ms |
| Takedown propagation (synthetic: disable a canary link, probe every region) | 99% within 60 s |
| Read-after-create (synthetic create + cross-region probe) | 99.9% within 2 s |
| Analytics freshness (consumer lag + watermark) | p99 < 2 min |

Dashboards: hit ratio per tier and store reads/s, 404s and filter rejects per IP prefix, top-k
hot codes (Space-Saving, [`partitioning/hotkeys.hpp`](../partitioning/hotkeys.hpp)), dropped click
events. Page on multi-window burn rates (errors now ÷ errors the SLO allows,
[`observability/slo.hpp`](../observability/slo.hpp)).

## 11. Cost

Approximate on-demand list prices: the [cheat sheet's](README.md) canonical prices (4-vCPU VM
~\$140/month, cache RAM ~\$10/GB-month all-in, tiered internet egress from \$0.09/GB, object
storage ~\$0.023/GB-month) plus this doc's own labelled assumptions: SSD-backed KV storage
~\$0.10/GB-month including its instances; CDN ~\$0.01 per 10,000 HTTPS requests.

| Item | Arithmetic | \$/month |
|---|---|---|
| Redirect fleet, 3 regions | 15 x 3 = 45 x \$140 | 6,300 |
| Cache, 3 regions | 6 x 3 = 18 nodes x 64 GB x \$10 | 11,500 |
| Link store, year 1, full copy per region | 55 TB x 3 regions = 165 TB x \$0.10/GB | 16,500 |
| Egress | 116,000/s x 500 B x 2.6 M s/month = 150 TB, tiered: 10 TB x \$0.09 + 40 TB x \$0.085 + 100 TB x \$0.07 | 11,300 |
| Analytics | Kafka ~3,000 + stream job ~1,500 + 90 days raw (180 TB, ~5–10x compressed = 18–36 TB) ~600 + aggregates ~2,000 | ~7,000 |
| **Total** | | **~53,000** |
| *A request-priced CDN for every redirect* | 10 B/day x 30 = 300 B requests / 10,000 x \$0.01 | ***~300,000*** |

**The last row changes the architecture.** A redirect is a tiny response, so per-request CDN
pricing costs ~6x everything else (\$300k vs \$53k). At this scale you negotiate committed pricing, keep only an
edge DDoS layer, or run your own regional fleets with anycast. **Main lever after that:** the
store grows ~\$16,500/month each year; most links get nearly all their clicks in their first days,
so tier cold links to object storage and keep a single copy (home region) of links older than a
year.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Shorten, redirect, analytics | + takedown, expiry, private links, read-after-create, quantified SLOs | Redirect as a decades-long contract; abuse and takedown first-class |
| Data and storage | KV by code; base62 of counter or hash | Block allocation, conditional puts, CDC-fed owner index | Decodable keyed permutation as a free validity filter; storage-bound store, tiered |
| Scaling | Cache in front of the DB | L1, coalescing, leases, edge TTL math | Latency budget is network RTT and regions; home region encoded in the code |
| Failure handling | Cache down → DB | Failure table; analytics never blocks redirects | Static stability across allocator, Kafka, store outages; key custody scoped (a lost key costs minting and the filter, never a link) |
| Cost / operability | Not discussed | Machine counts, storage growth | Computes the CDN request bill and changes the design; abuse ops as the main running cost |
| Evolution | Not discussed | 8-char codes later | Makes the one irreversible decision (code format, alias rules) on day 1 |

**Principal-only insights:**

1. **Short codes are public capabilities.** At 1% density, 1,000 probes/s find 10 live links/s
   whatever the scheme. Privacy needs long random codes or auth, not a cleverer 7-char scheme.
2. **The irreversible decisions are tiny and early:** alphabet, length policy, alias syntax,
   permutation width, key custody. Stores, caches and regions can all be migrated later.
3. **The status code is a safety decision.** 301 trades takedown ability and analytics for a
   little latency; the takedown SLO, not performance, picks the code and TTL.
4. **The expensive parts are not the map:** analytics bytes (40x the links), abuse operations,
   and per-request edge pricing.
5. **Permanence is organisational, and the domain is the single point of failure.** Shorteners
   get retired (goo.gl); links printed on packaging need a read-only mode, an export path and
   domain ownership that outlive the team. A registry action, a lapsed renewal, or the domain
   landing on mail-provider and browser blocklists because of phishing on your platform breaks
   every link at once, and no replica helps (the `.ly` registry took the vb.ly shortener offline
   in 2010). Abuse operations protect the domain's reputation; branded custom domains isolate it
   per large customer; a registrar lock and a separate domain for internal links cap the blast
   radius.

## 13. Common mistakes and red flags

- Fifteen minutes on hashing vs base62, never reaching caching, abuse or analytics.
- Truncated hashes with no collision handling; one auto-increment row on every create; raw sequential codes.
- A synchronous click counter in the link row; 301 "because it's faster" with no word on takedowns.
- An unsized Bloom filter of all codes in every server (hundreds of GB within years).
- Negative-caching a 404 for a link created a moment ago in another region.
- Logging full long URLs (they contain secrets); allowing destination edits by default.
- No cost discussion, or a CDN in front of everything without checking request pricing.

## 14. Follow-up questions

1. How do custom aliases avoid colliding with generated codes?
   <details><summary>Answer</summary>

   Separate the namespaces by syntax: generated codes are exactly 7 base62 characters; aliases
   must be 8+ characters or contain `-`. Both use a conditional put on the same `code` key, so
   the store's per-key linearizability enforces uniqueness; a taken alias gets 409. Keep a
   reserved-word list (`api`, `login`, brand names).

   </details>

2. How do you make codes non-sequential without random retries?
   <details><summary>Answer</summary>

   Allocate counter values in blocks, then apply a keyed bijection (a 4-round Feistel network
   on 40 bits) before base62. A bijection cannot collide, so no retries; the key hides the order;
   invertibility gives a free validity check against the allocated high-water mark. It is
   obfuscation, not secrecy.

   </details>

3. A link goes viral at 100,000 clicks/s. What breaks and what do you do?
   <details><summary>Answer</summary>

   One cache shard saturates (one key, one NIC, one core). An in-process L1 with a 1–5 s TTL
   turns 100,000/s into (servers / TTL) cache reads/s, e.g. 45 / 5 = 9/s. Singleflight and leases
   cover the cold moment. Producers pre-aggregate its click events so one Kafka partition isn't
   flooded. Beyond that, cache that code at the edge.

   </details>

4. How do you take a phishing link down within a minute everywhere?
   <details><summary>Answer</summary>

   Set `status = takedown` with a new version; CDC deletes the cache entry with a versioned
   tombstone (a racing fill cannot resurrect it) and broadcasts the code to a blocked set every
   redirect server checks first, which also beats L1 TTLs. Browser caches are bounded by the 60 s
   max-age, which is why the default is 302, not 301. Purge the CDN if you use one.

   </details>

5. A user creates a link in Europe; a friend clicks it in the US 200 ms later. What happens?
   <details><summary>Answer</summary>

   The US replica may not have it yet. The US redirect service misses, learns from the code's
   counter block that its home is the EU, and reads it from there synchronously (~70–80 ms) rather
   than returning 404. It negative-caches only after the home region also says "not found".

   </details>

6. How do you count unique visitors per link per day?
   <details><summary>Answer</summary>

   HyperLogLog per (code, day) in the stream job: sparse for low-traffic links, dense (12 KB,
   standard error 0.81%) for popular ones; sketches merge, so weekly uniques are the union of dailies.
   Hash truncated IP + user agent, never store raw identifiers. Exact sets are unbounded memory
   for viral links.

   </details>

7. Can you prevent enumeration of all links?
   <details><summary>Answer</summary>

   Not fully: at 1% density random probes find live links. Reduce the yield: the validity filter
   rejects impossible codes in memory, 404s are rate-limited per IP and ASN, scanners are alerted
   on. Content that must stay private gets long random codes or destination-side auth.

   </details>

8. The cache cluster comes back empty at peak. Do you survive?
   <details><summary>Answer</summary>

   Only if planned. A region's ~117,000 redirects/s (175,000 after a region loss) would hit its
   store: 4x the normal ~29,000 misses/s and well above the ~70,000 point reads/s its 14
   storage-bound nodes serve. Never restart
   all nodes at once; L1 absorbs the hottest links; coalescing and leases stop per-key herds; the
   store has admission control so it degrades latency instead of collapsing; and a cold-cache load
   test is a release gate.

   </details>

9. What changes if links must be editable?
   <details><summary>Answer</summary>

   The mapping is mutable, so caching needs real invalidation (versioned entries and
   tombstones, shorter L1 TTLs, CDC deletes) and 301 is out (browsers would keep the old
   destination). Re-run safety checks on every edit, keep an audit log, and add review or delay
   for edits to links with large click counts to stop bait-and-switch.

   </details>

10. What would you build first, and what would you defer?
    <details><summary>Answer</summary>

    First: link service with block allocation and permutation, the KV store, redirect service
    with cache and L1, safety checks and takedown, the Kafka click log with simple aggregates.
    Run it in three regions from launch (the 99.99% target for printed links cannot rest on one
    region), with homed writes. Defer: edge compute, cold tiering, rich analytics, active-active
    aliases. Decide on day 1 only the irreversible parts: code format, alias syntax, key
    custody, the 302 default.

    </details>

### Variants to practice

1. **Enterprise customers are billed per redirect, so click counts must be exact and auditable instead
   of ±0.1%.**

   <details><summary>What changes</summary>

   Section 6.4's rule that click events are dropped and counted when Kafka is slow becomes a revenue
   leak. Every redirect server now appends events to a local durable spool (an append-only file,
   group-committed every few ms) and ships them later: 350,000 x 200 B = 70 MB/s fleet-wide, under 2
   MB/s per server, which is cheap. Each event carries a unique id (server id + sequence) and the
   aggregator dedupes by id inside checkpointed state with idempotent or transactional sinks, so
   at-least-once transport yields exactly-once counts ([`stream_processing`](../stream_processing/)
   section 12). The contract must define a billable click: the 60 s browser cache of section 6.2
   means repeat clicks never reach you, and bots must be excluded by a published rule, not a silent
   heuristic. HyperLogLog uniques stay a display metric; anything billed is counted exactly and
   reconciled daily against load-balancer logs.

   </details>

2. **Active-active in 3 regions: custom aliases are a third of all creates, can be created in any
   region, and must be globally unique.**

   <details><summary>What changes</summary>

   Section 7 accepts a synchronous cross-region conditional put for aliases because they are rare;
   at ~1,200 alias creates/s at peak (a third of 3,500) that path is the create path. Put aliases in
   a consensus-replicated store with one replica per region, partitioned by alias hash so leaders
   spread across regions: a create commits when its partition's leader and the nearest follower
   agree, so it costs at least one cross-region round trip (tens of ms within a continent, 70–150 ms
   across oceans), plus a forwarding hop when the leader is elsewhere ([`consensus`](../consensus/)
   section 10). No design gets global uniqueness for less, so the alias create SLO is renegotiated,
   not engineered away. The redirect side changes too: an alias, unlike a generated code, does not
   encode its home region, so a miss on a fresh alias does a linearizable read (ReadIndex through
   the leader, section 9 of the same module) before answering 404 or negative-caching.

   </details>

3. **Links guard private documents: a botnet probing $10^9$ codes a day must find fewer than one live
   link per year, even after 10 years of creation.**

   <details><summary>What changes</summary>

   After 10 years there are $3.65 \times 10^{11}$ live links and the botnet sends
   $3.65 \times 10^{11}$ probes a year. Expected hits are probes × links ÷ code space, so for fewer
   than one hit the code space must exceed
   $(3.65 \times 10^{11})^2 = 1.3 \times 10^{23} \approx 2^{77}$; the 7-character space of section
   6.1 is 10% full by then and yields about $4 \times 10^{10}$ hits a year. Codes become 16 random
   base62 characters (95 bits) from a CSPRNG: collisions are negligible, so the conditional put
   almost never retries, but counter blocks and the Feistel permutation go, and with them the free
   validity filter of 6.1 and the home region encoded in the code (section 7). Every random probe
   now reaches the cache or the store, so negative caching and per-IP and per-ASN 404 limits
   ([`security`](../security/) section 14) carry the load the filter used to absorb, and the home
   region needs an explicit prefix character. A code is now a capability: keep it out of analytics
   and logs, because one leak makes it public forever.

   </details>

4. **The shortener wraps every link sent in a messaging app: 10 B creates a day, an average of one
   click per link, most links never clicked.**

   <details><summary>What changes</summary>

   Reads now equal writes, so the design stops centring on hot-read caching and becomes mint- and
   storage-bound. At $3.65 \times 10^{12}$ links a year the 40-bit counter of section 6.1 lasts 0.3
   years, so start at 8 characters with the 47-bit permutation ($2^{47} = 1.4 \times 10^{14}$, 38
   years). Storage is $10^{10} \times 500$ B = 5 TB/day, 1.8 PB/year before replication instead of
   18.3 TB, so links get a retention TTL that compaction enforces instead of per-row deletes
   ([`storage_engines`](../storage_engines/) section 7), and repeated shares of one popular URL
   dedupe by URL hash, the "dedupe is the product" row of 6.1, since per-sender analytics is not the
   product here. Cache-aside fills are wasted on links nobody clicks: write each new link into the
   cache for its first hour, when nearly all its clicks arrive, and let older ones fall through to
   the store.

   </details>

## 15. Real-world references

- **TinyURL** (2002, Kevin Gilbertson): the first popular shortener; two decades of live links.
- **Twitter's t.co** (introduced 2010, wrapping links in tweets from 2011): a shortener as a safety
  and measurement layer, checking destinations against malicious-site lists and counting clicks.
  Source: Twitter help center and blog posts on t.co.
- **Google URL Shortener (goo.gl):** creation of new links ended in 2019; in 2024 Google
  announced that existing links would stop redirecting in August 2025, later narrowing this to
  links without recent activity. Permanence is a product promise that outlives teams. Source:
  Google Developers Blog (2018, 2024, 2025).
- **vb.ly (2010):** the `.ly` registry (Libya) removed the vb.ly shortener's domain over its
  content rules and restricted short `.ly` names to local registrants: a whole shortener lost
  to a registry decision. Source: Ars Technica, *Libya's domain "morality" crackdown worries URL
  shorteners*, October 2010.
- **Flickr ticket servers:** Kellan Elliott-McCrea, *Ticket Servers: Distributed Unique Primary
  Keys on the Cheap*, Flickr engineering blog, 2010, the counter-allocation idea behind block
  allocation (toy: `TicketServer` in [`partitioning/ids.hpp`](../partitioning/ids.hpp)).
- **Feistel permutations:** Luby and Rackoff, *How to Construct Pseudorandom Permutations from
  Pseudorandom Functions*, SIAM Journal on Computing, 1988.
- **HTTP semantics and caching:** RFC 9110 and RFC 9111 (IETF, 2022) define the redirect codes
  and their default cacheability. **Google Safe Browsing**: the common source of malware and
  phishing verdicts for browsers and link services.
- **Caching:** Nishtala et al., *Scaling Memcache at Facebook*, USENIX NSDI 2013 (leases,
  commit-log-driven invalidation); see [`caching/`](../caching/) section 13 and the cache design in
  [`25-distributed-cache.md`](25-distributed-cache.md).
