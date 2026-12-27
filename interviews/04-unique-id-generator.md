# Design a unique ID generator (Snowflake)

> **Asked at:** Twitter/X-style social products, Meta, Amazon, Uber, Discord-style chat companies, Databricks and other infra teams; often a 30-minute warm-up or a deep dive inside a bigger design · **Difficulty:** ★☆☆ · **Time:** 30–45 min (45–60 with the principal-level extensions)
> **Concepts:** [`partitioning`](../partitioning/), [`replication`](../replication/), [`consensus`](../consensus/), [`storage_engines`](../storage_engines/), [`estimation`](../estimation/), [`observability`](../observability/)
> **Prerequisite reading:** [`partitioning/`](../partitioning/) section 12 (unique IDs, and the `Snowflake` generator in [`partitioning/ids.hpp`](../partitioning/ids.hpp)); [`replication/`](../replication/) on clocks ([`replication/clocks.hpp`](../replication/clocks.hpp)); [`consensus/`](../consensus/) on leases and fencing

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Every candidate draws 41 bits of time, 10 bits of worker and 12 bits of sequence. The interview
is decided by what comes after the drawing: why that bit budget and not another, who hands out
worker ids and how a reused worker id avoids colliding with its previous owner, what happens
when the clock jumps backwards, and what the ID does to every B-tree and range-partitioned store
it lands in.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: size, ordering, rate, embedded vs service, regions, lifetime, privacy | You ask about 64-bit and ordering before proposing UUIDs |
| 5–10 | Estimates: IDs/s, per-worker rate, number of generators, years of timestamp, storage of 64 vs 128 bits | Numbers pick the bit layout |
| 10–15 | Options: auto-increment, ticket server, segments, Snowflake, UUIDv4/v7 | A comparison table, a choice |
| 15–25 | Design: bit layout, generator algorithm, worker-id leases, API | Sequence overflow and clock steps handled explicitly |
| 25–40 | Deep dives: bit budget, worker-id reuse, clocks, effects on storage | Uniqueness that does not depend on clocks |
| 40–45 | Failures, scaling, wrap-up | 10x processes, epoch exhaustion, JavaScript |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Must IDs fit in 64 bits? | A `BIGINT` key is half the index of a 128-bit UUID; many existing schemas require it |
| Must they sort by creation time? Strictly, or roughly? | Roughly (k-sorted: no ID is more than $k$ ms from its sorted place) is cheap; strictly increasing across the fleet needs a central sequencer |
| How many per second, fleet-wide and per process? | Sizes the sequence field |
| Embedded library, or a network service? | A library removes a runtime dependency; a service supports clients that can't embed |
| Gaps allowed? | Gap-free sequences (invoice numbers) are a different, much harder problem |
| Multi-region? | Region bits, no cross-region coordination |
| How long must the scheme last? | Timestamp bits and epoch |
| May IDs reveal creation time or volume? | Time-based IDs leak creation time; sequential ones leak volume |
| Consumed by JavaScript? | Doubles keep 53 binary digits, so they are exact only to $2^{53}$ ($2^{53} + 1$ rounds to $2^{53}$): send IDs as strings |

**Functional requirements.** `next_id()` returns a unique 64-bit integer; batch generation;
`parse(id)` returns timestamp, region, worker and sequence (debugging, TTL by age, sharding by
time); an RPC endpoint for clients that cannot embed the library.

**Non-functional requirements.**

| Property | Target |
|---|---|
| Uniqueness | **Zero** duplicates, ever: a correctness invariant, not an SLO |
| Size | 64-bit signed, always positive (sign bit 0) |
| Order | Monotonic per generator; k-sorted across the fleet within clock skew (~10 ms) |
| Throughput | 700,000/s fleet peak; bursts of 100,000/s from one process |
| Latency | < 1 µs embedded; over RPC p99 < 1 ms (99 of 100 calls are faster) |
| Availability | No network call per ID, and generation survives a coordination-store outage of at least 30 s (an etcd leader election alone takes seconds): an ID outage blocks every write in the company |
| Lifetime | ≥ 50 years from the epoch |

**Out of scope:** gap-free business sequences (section 14 covers them briefly), secret tokens.

## 2. Back-of-the-envelope estimates

Assumptions: **500 M DAU x 40 ID-consuming writes/day** (posts, comments, likes, messages,
events), peak 3x, event spikes 10x; 4,500 write-path processes across 3 regions today.

- **Fleet rate:** $500 \times 10^6 \times 40 = 2 \times 10^{10}$ IDs/day; over the 86,400 s of a day
  $2 \times 10^{10} / 86{,}400 = 231{,}481$/s average; **x3 = 694,000/s peak**; x10 events ≈ 2.3
  M/s.
- **Per process:** $694{,}000 / 4{,}500 = 154$/s on average at peak. A hot process might burst to 100,000/s = **100 per ms**.
- **Generators:** 4,500 processes = 1,500 per region. With autoscaling churn and growth headroom, a pool of 2–3x the live count: **~4,096 worker ids per region**, i.e. 12 bits.
- **Timestamp:** 41 bits of milliseconds = $2^{41} = 2.199 \times 10^{12}$ ms, and a year has
  $3.156 \times 10^{10}$ ms: **69.7 years** (epoch 2026-01-01 → September 2095).
- **Sequence:** 100 per ms per process at worst → **7 bits** (128/ms = 128,000/s per worker) leaves headroom.
- **Region:** 3 bits = 8 regions.
- **Total:** $41 + 3 + 12 + 7 = 63$ bits plus the sign bit. Capacity: $8 \times 4{,}096 \times 128{,}000 = 4.2 \times 10^9$ IDs/s, 6,000x the peak.
- **64 vs 128 bits:** each ID is stored ~4 times (primary key plus ~3 foreign keys/indexes). 8 extra bytes x 4 x $2 \times 10^{10}$/day = 640 GB/day = **234 TB/year** of extra storage before compression, and the same ratio in buffer-pool RAM for indexes.
- **Coordination load:** each process extends its worker-id reservation every 10 s: 150 small etcd writes/s per region (section 6.3). Generating IDs needs no coordination at all.
- **If built as a service instead:** 694,000 IDs/s in batches of 100 = 6,940 RPC/s: a handful of instances, but every write in the company now has a network dependency.

**So what.** Throughput is a non-issue: the default 12-bit sequence (4,096/ms) is 40x more than any
process needs, while 10 worker bits (1,024) is too few for an embedded library across 4,500
processes. **The bit budget, not the algorithm, is the design**: we move bits from sequence to
workers. And the choice of 64 over 128 bits is worth hundreds of TB per year.

## 3. API design

**Library (the primary interface).**

```cpp
IdGenerator gen = IdGenerator::start(2, etcd);        // region 2: acquires a worker id, waits if needed
std::int64_t order_id = gen.next_id();                // ~100 ns, no I/O
std::vector<std::int64_t> ids = gen.next_ids(500);    // borrows ~4 ms of logical time at 128/ms
ParsedId p = parse(order_id);  // {unix_ms 1795003200000, region 2, worker 1234, sequence 5}
```

**RPC for clients that cannot embed** (edge workers, scripts, other languages without the library):

```protobuf
service IdService {
  rpc Generate(GenerateRequest) returns (GenerateResponse);
  rpc Parse(ParseRequest) returns (ParsedId);
}
message GenerateRequest  { uint32 count = 1; }        // 1..1000
message GenerateResponse { repeated fixed64 ids = 1; }
message ParseRequest     { fixed64 id = 1; }
message ParsedId { int64 unix_ms = 1; uint32 region = 2; uint32 worker = 3; uint32 sequence = 4; }
```

Errors: `UNAVAILABLE` when the instance has lost its reservation or its clock is too far behind
(clients retry on another instance); `INVALID_ARGUMENT` for count outside 1..1000. No
idempotency is needed: a retried `Generate` simply returns different IDs, and unused IDs are
harmless gaps.

**On the wire to browsers, IDs are strings.** The example `116507698791606533` (2026-11-18 12:00
UTC, region 2, worker 1234, sequence 5) is above $2^{53}$, so `JSON.parse` would silently round it.
An ID is about (ms since the epoch) $\times 2^{22}$, so it passes $2^{53}$ after only
$2^{53 - 22} = 2^{31}$ ms = **25 days**:

```json
{"id": "116507698791606533", "created_at": "2026-11-18T12:00:00Z"}
```

## 4. Data model and storage choice

The generator has almost no data; the coordination state is tiny and lives in a consensus store
(etcd or ZooKeeper, one 5-node cluster per region):

```text
/idgen/config                      -> {epoch_ms: 1767225600000, layout: "41-3-12-7", version: 1}
/idgen/r2/owner/1234               -> {host, pid, started_at}            attached to an etcd lease (TTL 30 s)
/idgen/r2/hwm/1234                 -> {reserved_until_ms: 1795003261501}  durable, no lease
```

| Access pattern | Rate | Key | Notes |
|---|---|---|---|
| Generate an ID | 694,000/s fleet | none (in memory) | No I/O |
| Acquire a worker id at startup | ~1/s per region (churn) | `/idgen/r2/owner/*` | Transaction: pick the id with the oldest reservation, create-if-absent + read `hwm` |
| Extend the reservation | 150/s per region | `/idgen/r2/hwm/{w}` | Transaction guarded by owning the lease |
| Read layout/epoch | at startup | `/idgen/config` | Immutable after launch |
| Parse an ID | anywhere | none | Pure bit arithmetic |

**Why a consensus store.** Worker-id ownership is mutual exclusion: two live owners of one id
produce duplicates. That needs linearizable compare-and-set and leases, exactly what etcd and
ZooKeeper provide ([`consensus/`](../consensus/)). It is off the generation path, so its
latency and availability only matter at startup and every 10 s for renewal, and a renewal
outage of up to ~50 seconds is invisible (section 6.3).

**Bit layout (ours):**

| Bits | 63 | 62..22 | 21..19 | 18..7 | 6..0 |
|---|---|---|---|---|---|
| Field | sign = 0 | ms since 2026-01-01 (41) | region (3) | worker (12) | sequence (7) |

## 5. High-level design

```mermaid
flowchart LR
    subgraph REGION["Region 2"]
        APP1["Service process<br/>embedded generator<br/>worker 1234"]
        APP2["Service process<br/>embedded generator<br/>worker 1235"]
        IDS["ID service<br/>stateless pool, batches"]
        ETCD[("etcd, 5 nodes<br/>owners + reservations")]
        TIME["Time sync<br/>chrony, slew only, leap smear"]
        DB[("Databases<br/>unique constraint on id")]
    end
    EDGE["Edge or non-JVM clients"] --> IDS
    APP1 -- "startup + renew every 10 s" --> ETCD
    APP2 -- "startup + renew every 10 s" --> ETCD
    IDS -- "startup + renew" --> ETCD
    TIME -.-> APP1
    TIME -.-> APP2
    TIME -.-> IDS
    APP1 -- "rows keyed by id" --> DB
    APP2 -- "rows keyed by id" --> DB
    MON["Monitoring<br/>clock offset, lead, refusals"] -.-> APP1
```

- **Embedded generator** in every process that creates entities: no network hop, no shared
  failure domain. It is the default; the service exists only for clients that cannot embed it.
- **etcd per region** assigns worker ids and stores reservations; regions never coordinate
  with each other because the region bits keep their ID spaces disjoint.
- **Time sync**: NTP/chrony configured to **slew, never step**, with leap smearing, so the clock
  almost never moves backwards; the generator still handles it when it does.
- **Databases** keep a primary-key uniqueness constraint: the last line of defence, and the
  detector that tells you if the invariant ever breaks.

```mermaid
sequenceDiagram
    participant P as Process
    participant E as etcd
    participant C as Local clock
    P->>E: txn pick the worker id with the oldest reservation, 1234, create owner/1234 with lease, read hwm/1234
    E-->>P: ok, previous reserved_until 1795003201500
    P->>C: now
    C-->>P: 1795003201200, the old owner's reservation still has 300 ms to run
    P->>P: start logical time at max of now and 1795003201501, lead 301 ms, allowed
    P->>E: txn if lease held, set hwm/1234 to start plus 60000
    E-->>P: ok, reserved_until 1795003261501
    loop every request
        P->>P: next_id, no I/O
    end
    loop every 10 s
        P->>E: extend reserved_until to max of stored and now plus 60000
    end
    Note over P,E: if renewals fail, issue only up to reserved_until, about 50 s of runway, then refuse
```

## 6. Deep dives

### 6.1 Choosing the scheme

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| DB auto-increment per shard | Shard $k$ of $n$ uses offset $k$, step $n$ (three shards: 1, 4, 7… / 2, 5, 8… / 3, 6, 9…, which never meet) | Compact, simple | Resharding changes the step; ordered only per shard | Few, fixed shards |
| Ticket server (Flickr) | A dedicated MySQL table hands out `LAST_INSERT_ID()`; two servers with odd/even steps | 64-bit, dense | Network call per ID (or batch); central dependency; not time-ordered across servers | Moderate rates, small teams |
| Segment allocation (Meituan Leaf-segment) | Each server leases a range of 1,000–100,000 values from a DB row, prefetching the next range in the background | Near-sequential, few DB calls, survives short DB outages | Ranges interleave across servers; restart wastes a range | Business sequences that should look increasing |
| **Snowflake-style** | Time + region + worker + sequence, generated in memory | 64-bit, k-sorted, no runtime coordination | Worker-id assignment, clock behaviour | **High rate, 64-bit keys (our choice)** |
| Instagram-style | Same, but the "worker" field is the logical shard, generated inside the database | The ID names its shard; no new service | Rows can never change logical shard | IDs that must route to a shard |
| UUIDv7 / ULID | 48-bit ms timestamp + 74/80 random bits | No coordination at all | 128 bits; leaks time | New systems without a 64-bit constraint |
| UUIDv4 | 122 random bits | Unguessable, no coordination | 128 bits; random B-tree inserts | Public tokens, idempotency keys |

**Why not random 64-bit IDs?** $n$ IDs make about $n^2/2$ pairs, and each pair is equal with chance
$2^{-64}$. A billion IDs therefore expect $10^{18}/2^{65} = 0.027$ collisions. The chance of at
least one is $P \approx 1 - e^{-n^2/2^{65}}$ (the birthday bound), almost the same number while it
is small. `ids.hpp` evaluates it: $2.7 \times 10^{-8}$ at a million IDs but **2.7% at a billion**. We
generate a billion every 72 minutes. Random needs 122 bits; then you might as well use UUIDv7.

**Why not a central service?** A library has the same uniqueness guarantee with no network hop and
no shared failure domain. Twitter's original Snowflake was a service (a small Thrift server);
that made sense when callers were many languages on a shared platform. Build the service only for
callers that need it.

### 6.2 The bit budget

Take Twitter's 41 / 10 / 12 bits at 1 ms: $2^{41}$ ms is 69.7 years, $2^{10} = 1{,}024$ generators,
and $2^{12} = 4{,}096$ IDs per ms from each. In general, with $T$ timestamp bits of unit $u$, $W$
worker bits and $S$ sequence bits ($T + W + S = 63$):

```math
\text{lifetime} = 2^{T} u, \qquad \text{generators} = 2^{W}, \qquad \text{rate per generator} = \frac{2^{S}}{u}
```

| Layout | Time | Generators | Per-generator rate | Lifetime |
|---|---|---|---|---|
| Twitter Snowflake: 41 ms / 10 worker (5 datacenter + 5 worker) / 12 seq | 1 ms | 1,024 | 4.1 M/s | 69.7 years |
| Instagram: 41 ms / 13 logical shard / 10 seq | 1 ms | 8,192 shards | 1.0 M/s per shard | 69.7 years |
| Discord: 42 ms / 5 worker + 5 process / 12 increment (unsigned 64-bit, epoch 2015) | 1 ms | 1,024 | 4.1 M/s | 139 years |
| Sonyflake: 39 time / 8 seq / 16 machine | 10 ms | 65,536 | 25,600/s | 174 years |
| **Ours: 41 ms / 3 region + 12 worker / 7 seq** | 1 ms | 8 x 4,096 | 128,000/s | 69.7 years |

Every bit moved between fields doubles one capacity and halves another. Read the table as
the trade the designers made: Twitter assumed few, very busy generators; Sonyflake assumed many
machines (the default worker id is the low 16 bits of the private IP) and accepted 10 ms
resolution for a longer lifetime; we embed the generator in every process, so we need many
workers and few sequence bits.

**Two cautions.** Fewer sequence bits mean a hot process borrows future milliseconds sooner
(section 6.4); measure the per-process peak, not the fleet average. And **the layout is
effectively permanent**: IDs end up in URLs, logs, caches, partner systems and analytics
pipelines that parse them. Changing it later means a new epoch or a new ID type. If you can
spare it, a layout-version bit is cheap insurance; we spend our spare capacity on region bits
instead.

### 6.3 Worker ids: assignment and safe reuse

Two live processes with the same worker id produce duplicates whenever they hit the same
millisecond and sequence. This is the one piece of coordination you cannot remove.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Static config | Each host's id in a config file | No dependency | Manual; duplicated configs are silent disasters | Small fixed fleets |
| Derived from IP/MAC (Sonyflake default) | Low 16 bits of the private IP | Zero coordination | Collisions across VPCs, containers sharing an IP, reused IPs | One flat network, one process per IP |
| ZooKeeper sequential/ephemeral node | Create an ephemeral node, take the number | Automatic | Ephemeral node vanishes on session loss while the process may still run | With fencing (below) |
| etcd lease, naive | Own the id while the lease is alive | Automatic, linearizable | A paused process can outlive its lease; a new owner with a slow clock overlaps the old owner's timestamps | Never alone |
| **etcd lease + time reservations** | The owner may only issue timestamps up to `reserved_until`, stored durably and extended every 10 s; a new owner starts **after** the previous reservation | Uniqueness independent of clocks and pauses | One write per 10 s per process; a dead owner's id idles for one reservation period | **Our choice** |

**Why the naive lease is unsafe.** Old owner A holds worker 1234, issued IDs at timestamps up to
10:00:05.000 by its clock, then paused for 40 s (GC, VM freeze); its lease expired. New owner B gets
1234 at 10:00:40 true time, when *its* clock, 50 s slow, shows 09:59:50: B issues timestamps from
there, overlapping A's. When A wakes, it continues issuing too, unaware it lost the lease.
Duplicates from two directions: clock skew and the zombie owner. This is the fencing problem of
[`consensus/lock.hpp`](../consensus/lock.hpp), and the fix is the same idea: a monotonic token, here
**time itself as stored in etcd**.

**Time reservations.** Owner A writes `hwm/1234 = reserved_until` (now + 60 s) every 10 s, in a
transaction that succeeds only while A's lease is valid, and **never issues a timestamp greater
than the last reservation it successfully wrote**. B, on acquiring 1234, reads `hwm/1234` and starts
its logical time at `max(now, reserved_until + 1)`, whatever its own clock says. Then:

- every ID A ever issues has timestamp $\le$ the stored `reserved_until`;
- every ID B issues has timestamp $\gt$ it;

so A's and B's IDs are disjoint **regardless of clock skew or pauses**. A zombie A can issue at
most up to its reservation, which B never overlaps. If A's renewal transaction committed but the
reply was lost, the stored value only grows, which keeps the inequality. Uniqueness now depends
only on etcd's linearizability and a local comparison; clocks affect only **order**.

**Sizing the reservation.** Its length is the coordination outage you survive: if etcd is
unreachable, running processes keep issuing until `reserved_until`, then refuse. An etcd leader
election alone takes seconds (the default election timeout is 1 s; a real failover takes several),
so a 2 s reservation would turn every election into a region-wide write outage. Reserve 60 s ahead
and renew every 10 s: 150 transactions/s per region, and any etcd outage shorter than ~50 s is
invisible. The price of a long reservation is that a dead process's worker id stays unusable for up
to a minute, so a new process **takes the id with the oldest reservation**: with 4,096 ids and
~1,500 live processes, that reservation has almost always passed, so the process starts at its own
`now` instead of "in the future". If it has not passed yet, the new owner starts after it, which the
2 s lead bound of section 6.4 either allows or turns into a short wait. The pool must exceed the
live processes plus those that died within the last reservation period (at our churn, one process
per second for 60 s, ~60 per region). Processes that cannot reach etcd at startup cannot start
generating: that is the static-stability trade-off to state explicitly.

### 6.4 Clocks that go backwards

Wall clocks step backwards: an NTP correction, a VM migration, a manually fixed clock, a leap
second handled by stepping. If the generator just keeps going, it reissues
`(ms, worker, sequence)` triples. The module's negative control shows it: a 5 ms step back with
the handling disabled produces **150 duplicate IDs** in `partitioning/ids.hpp`.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Ignore | Use the wall clock as is | None | Duplicates after any step back | Never |
| Refuse | Raise if `now < last_ms` | Safe | Unavailable for the step's duration; a fleet-wide NTP step stops all writes | Large steps |
| Wait it out | Sleep until `now > last_ms` (`ids.hpp` does this up to 10 ms, refuses beyond) | Safe, timestamps stay true | Latency spike up to the tolerance | Small steps |
| **Logical clock** | `ts = max(now, last_ms)`; on sequence exhaustion take `last_ms + 1`; refuse only if `ts` leads the wall clock by more than a bound or passes the reservation | Never waits for small steps, never duplicates | Embedded timestamps can run ahead of real time by up to the bound | **Our choice**, bound 2 s |
| Hybrid logical clock | Physical time + logical counter, merged with timestamps seen in messages | Captures causality between services | Overkill for IDs; needs message propagation | Causal ordering ([`replication/clocks.hpp`](../replication/clocks.hpp)) |

```cpp
std::int64_t next_id() {              // SEQ_MASK = 127 (7 bits), MAX_LEAD_MS = 2,000
    const std::int64_t now = clock.now_ms();
    std::int64_t ts = last_ms;
    int seq = last_seq + 1;           // same ms, or the clock stepped back
    if (now > last_ms) {              // time moved forward
        ts = now;
        seq = 0;
    } else if (seq > SEQ_MASK) {      // sequence exhausted: borrow the next ms
        ts = last_ms + 1;
        seq = 0;
    }
    if (ts > reserved_until || ts - now > MAX_LEAD_MS)
        throw Unavailable("reservation exhausted or clock too far behind; retry elsewhere");
    last_ms = ts;
    last_seq = seq;
    return (ts - EPOCH_MS) << 22 | region << 19 | worker << 7 | seq;
}
```

The last line puts the four fields side by side: `x << 22` is x times $2^{22}$, which leaves 22 zero
bits for the others, and `|` fills them in. `(ts, seq)` strictly increases on every call (compare
`ts` first, then `seq`: (5, 3) < (5, 4) < (6, 0)), so one generator can never repeat itself, and
section 6.3 keeps different owners of the same worker id apart. The function is tens of
nanoseconds of work; protect it with a mutex or pack `(ts, seq)` into one 64-bit word updated by
compare-and-swap.

**Prevention beats handling.** Configure time sync to slew (chrony's default behaviour after
startup) and smear leap seconds (Google and the major clouds smear across many hours), alert
when a host's offset exceeds 50 ms, and refuse to start the generator before the clock is
synchronized. The handling above is for the residual cases.

### 6.5 What the ID does to storage and ordering

**B-trees love time-ordered keys.** `LeafLevel` in [`partitioning/ids.hpp`](../partitioning/ids.hpp)
simulates 60,000 inserts into a B+-tree leaf level with a 64-page buffer pool:

| Key | Leaf fill factor | Buffer-pool miss rate |
|---|---|---|
| UUIDv4 (random) | 0.70 ($\approx \ln 2$) | 0.97 (almost every insert reads a page) |
| UUIDv7 (time-ordered) | 1.00 | 0.02 |
| Snowflake, 16 interleaved workers | 0.53 (toy split rule) | ~0.02: inserts stay near the right edge |

Why $\ln 2$: a page is half full after a split and then fills up. Under random inserts the share of
pages at fill $x$ falls like $1/x^2$, so the average fill is
$\int_{1/2}^{1} x \cdot x^{-2} dx = \ln 2 = 0.69$.

Random keys make every insert a random page read once the index outgrows memory; time-ordered
keys append to the rightmost pages. The Snowflake row is the subtle one: k-sorted is not sorted,
so within a millisecond inserts from many workers land just left of the right edge, and a naive
split rule leaves half-empty pages. Real engines handle this better, but **measure insert
locality with your real generator** ([`storage_engines/`](../storage_engines/) on B-tree splits).

**Range-partitioned stores hate them.** In Bigtable, HBase, or Spanner, a monotonically
increasing key sends every insert to the last tablet/split: one hot server. Spanner's
documentation explicitly warns against monotonically increasing primary keys and offers
bit-reversed sequences. Fixes: hash-partition by ID, prefix the key with a hash or the region and
worker bits, or bit-reverse the ID for the storage key while keeping the original for display and
sorting.

**What "sorted by ID" means.** Sorting by ID sorts by millisecond (to within clock skew and our
≤ 2 s logical lead), and arbitrarily within a millisecond. That is enough for feeds, cursor
pagination (`WHERE id < :cursor ORDER BY id DESC`) and time-bucketed partitions (Discord buckets
messages by channel and time derived from the ID). It is **not** a causal order: a reply can get a
smaller ID than the message it answers if they were generated on different hosts. If you need
"B after A" guarantees, carry A's ID and take `max(local, A + 1)`, or use a per-entity sequence.

## 7. Scaling and evolution

**10x processes (45,000).** 4,096 workers per region run out. Options in order of preference: one
generator per host shared by its processes (a sidecar or a shared-memory agent: hosts number in
the thousands, not tens of thousands); larger reservations to reduce etcd load; a new layout
version for new entity types (e.g. 2 region + 14 worker + 6 sequence). Don't change the layout of
existing entity types: old IDs must remain parseable.

**10x rate.** Per-process rate is what matters. At 1,000/ms in a single process, 7 sequence bits
force constant borrowing: give that process several worker ids and shard generation across its
threads.

**Multi-region.** Region bits make spaces disjoint with zero cross-region coordination. Evacuating
a region is free: processes elsewhere use their own region's bits. A 9th region needs a new layout
or reuse of a retired region code (only after its last reservation has passed).

**Epoch exhaustion (2095) and 128-bit migration.** Long before then, new entity types may adopt
UUIDv7 if 64-bit constraints are gone. Never reset the epoch in place: an ID from the new epoch
compares smaller than old ones and can collide with them.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | Impact |
|---|---|---|---|
| Clock steps back < 2 s | Lead metric (ts − wall) | Logical clock continues; no waiting | Timestamps briefly ahead of real time |
| Clock steps back > 2 s | Generator refusals | Refuse at once, alert, take the process out of rotation; it recovers by itself after (step − 2 s); fix time sync | Writes on that process fail over to others |
| etcd unavailable | Renewal errors | Issue until `reserved_until` (≥ 50 s of runway), then refuse; startup blocked | None for outages under ~50 s; beyond that, generation in the region stops: size the reservation from etcd's worst observed outage |
| Process paused past its lease (GC, VM freeze) | Lease expiry | Time reservations keep the zombie's IDs disjoint from the new owner's | None |
| Duplicate worker id via misconfiguration (two regions sharing a region code) | Unique-constraint violations | Region code in config validated against a registry at startup | Duplicates possible: this is why the DB constraint stays |
| Hot process exhausts the sequence | Borrow rate metric | Borrowing up to the lead bound; more worker ids per process | Timestamps run ahead under sustained overload |
| Wrong epoch deployed | IDs parse to absurd dates | Epoch read from etcd config, immutable; canary parse check | Potential collisions with other epochs: block the deploy |
| Leap second | Offset alerts | Smearing in time sync | None |

## 9. Security, privacy and abuse

- **IDs leak information.** A Snowflake reveals the creation time to the millisecond, the region,
  and the worker; sequential IDs reveal volume (the German tank problem: from $k$ IDs with maximum
  $m$ a competitor estimates the total as $m (1 + 1/k) - 1$; 3 IDs up to 900 suggest 1,199). For
  public resources where this matters, expose an opaque ID (a random token or an encrypted form of
  the internal ID) and keep the Snowflake internal.
- **IDs are not secrets.** Never rely on unguessability of time-based IDs; authorize every access.
  Use 122-bit random tokens for anything bearer-like (password resets, unlisted links).
- **Don't trust client-supplied IDs** for server-side entities. Clients may supply idempotency
  keys, not primary keys.
- **JavaScript precision:** send IDs as strings; a silently rounded ID points to someone else's
  record.

## 10. Observability and SLOs

| SLI | Target / alert |
|---|---|
| Duplicate IDs (primary-key violations attributable to the generator) | **0**; any occurrence is a SEV |
| Host clock offset from reference | p99 < 10 ms; alert at 50 ms |
| Logical lead (ts − wall clock) | p99 < 10 ms; alert when > 500 ms on any host |
| Generator refusals per second | 0 normally; page if sustained |
| Reservation renewal failures | Alert on consecutive failures from many processes (etcd trouble) |
| Worker-id pool utilization per region | Alert at 70% |
| ID service RPC latency | p99 < 1 ms |

A daily audit job samples IDs from major tables, parses them and checks that embedded timestamps
are close to `created_at` columns: drift reveals misconfigured epochs or clocks long before
duplicates do.

## 11. Cost

Approximate on-demand list prices (labelled): small instance for etcd ~\$150/month; SSD block
storage ~\$0.08/GB-month.

| Item | Arithmetic | \$/month |
|---|---|---|
| etcd, 5 nodes x 3 regions | 15 x \$150 | 2,250 |
| ID service for non-embedding clients | 3 instances x 3 regions x \$100 | 900 |
| Generation itself | in-process, ~100 ns per ID | ~0 |
| **Total** | | **~3,150** |
| *If IDs were 128-bit instead* | 234 TB/year extra x 3 replicas = 702 TB x \$0.08/GB, after year 1 | ***~56,000, growing every year*** |

The generator is nearly free; **the bit width is the expensive decision**. Compression and
real reference counts shrink the last row, but the order of magnitude, and the extra RAM needed
to keep indexes cached, is why large systems keep 64-bit keys.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | 64-bit, unique, sortable; draws Snowflake | Asks about rate per process, JS, multi-region, lifetime | Separates uniqueness (invariant) from order (best effort); names what IDs leak |
| Data and storage | Bit layout 41/10/12 | Derives the layout from estimates; B-tree locality | Quantifies 64 vs 128 bits in TB and \$; range-partition hotspots; layout as a permanent API |
| Scaling | More workers | Batching, per-host generators, region bits | Library over service: removes a company-wide runtime dependency |
| Failure handling | "Wait if the clock goes back" | Overflow and clock steps handled; worker ids from ZooKeeper/etcd | Time reservations: uniqueness independent of clocks and zombie processes, proven by an inequality |
| Cost / operability | Not discussed | Monitoring clock offset | Audit jobs comparing ID time with `created_at`; DB constraint as detector |
| Evolution | Not discussed | Epoch end date | Versioned layouts, never resetting an epoch, migration path to UUIDv7 for new types |

**Principal-only insights:**

1. **Make uniqueness independent of clocks.** Clock skew and zombie processes are normal;
   if uniqueness depends on them, it will fail eventually. Reservations stored in a linearizable
   store reduce the clock to an ordering hint.
2. **The most reliable ID service is no service, and its residual dependency is sized, not
   wished away.** An embedded library removes a network hop from every write path in the
   company; what remains is reservation renewal, so the reservation length must exceed the
   coordination store's worst outage (an election takes seconds). Taking the id with the oldest
   reservation makes a long reservation free.
3. **The layout is an API you can never change in place.** IDs escape into URLs, logs and partner
   systems; spend bits deliberately (region, version) and document the epoch.
4. **Width is money.** At $2 \times 10^{10}$ IDs/day, 8 bytes per reference is hundreds of TB per year
   and a larger working set in every database's buffer pool.
5. **IDs carry information.** Creation time and volume leak through IDs; decide with product and
   privacy, and expose opaque IDs where it matters.

## 13. Common mistakes and red flags

- Proposing UUIDv4 without noticing 128 bits and random B-tree inserts; or random 64-bit IDs
  without the birthday bound (2.7% collision chance at a billion IDs).
- A central ID service on every write path when a library would do.
- 10 worker bits for an embedded generator in thousands of processes.
- "Wait if the clock goes backwards" with no bound, or no handling at all.
- Worker ids from IP addresses in container networks, or leases without fencing.
- Claiming Snowflake IDs are strictly ordered across machines.
- Sending 64-bit IDs as JSON numbers to browsers.
- Resetting or changing the epoch in place.

## 14. Follow-up questions

1. Why not just use UUIDv4?
   <details><summary>Answer</summary>

   It is 128 bits (twice the index and foreign-key size) and random, so B-tree inserts hit
   random pages (fill ~70%, nearly every insert a page miss once the index exceeds RAM). It is the
   right choice for unguessable tokens. If 128 bits are acceptable, UUIDv7 keeps time order and
   needs no coordination.

   </details>

2. The clock jumps back 3 seconds on one host. What happens?
   <details><summary>Answer</summary>

   With the logical clock, the first call after the step computes `ts = last_ms` while `now` is
   3,000 ms behind, so the lead is already 3 s, past the 2 s bound: it **refuses immediately**
   (a step under 2 s would have been absorbed silently). The process is removed from rotation,
   callers retry elsewhere, the offset alert fires. About **1 s later** the wall clock is back
   within 2 s of `last_ms`, the lead drops under the bound and the generator issues again (still
   at `last_ms` plus sequence, so timestamps lead real time for 2 more seconds). No duplicates at
   any point. With chrony slewing, such steps should only happen on misconfigured
   hosts.

   </details>

3. How do you guarantee two processes never share a worker id?
   <details><summary>Answer</summary>

   You can't prevent a paused or partitioned process from believing it still owns an id, so make
   it harmless: owners only issue timestamps up to a reservation stored in etcd and extended under
   their lease, and a new owner starts after the previous reservation. Overlap in worker id never
   becomes overlap in `(timestamp, worker)`.

   </details>

4. Can these IDs be used as a strict order of events across services?
   <details><summary>Answer</summary>

   No. They are k-sorted: ordered by millisecond up to clock skew and the logical lead, arbitrary
   within a millisecond, and not causal. For causal order, propagate the predecessor's ID and
   take `max(local, predecessor + 1)`, or use a hybrid logical clock or a per-entity sequence.

   </details>

5. Finance wants invoice numbers that increase by exactly one. Use this generator?
   <details><summary>Answer</summary>

   No: gap-free sequences need a single serialization point per sequence, inside the same
   transaction that commits the invoice (a counter row locked per tenant). Gaps appear whenever a
   transaction rolls back after taking a number from anything else. Keep the Snowflake as the
   primary key and assign the invoice number separately.

   </details>

6. When would you put the shard id in the ID, Instagram-style?
   <details><summary>Answer</summary>

   When you want any service to route a request to the right shard from the ID alone, without a
   lookup, and when entities never move between logical shards. Use many logical shards (thousands)
   mapped to few physical servers, so resharding moves whole logical shards and never rewrites IDs.

   </details>

7. Your IDs are the primary key in Spanner and writes hotspot. Why, and what do you do?
   <details><summary>Answer</summary>

   Spanner range-partitions by key, and time-ordered keys all land in the last split. Use a
   bit-reversed version of the ID (or a hash prefix) as the storage key, keeping the original for
   display and sorting via an index; or switch to UUIDv4 for that table. Hash-partitioned stores
   (Cassandra, DynamoDB) don't have this problem.

   </details>

8. What happens in 2095?
   <details><summary>Answer</summary>

   41 bits of milliseconds from a 2026 epoch overflow in September 2095. Plan a new layout version
   or a migration to 128-bit IDs decades earlier; never wrap or reset the epoch, since new IDs
   would sort before and collide with old ones.

   </details>

9. How do you generate IDs in a browser or mobile client while offline?
   <details><summary>Answer</summary>

   Don't use the Snowflake there: clients have no worker id and unreliable clocks. Use UUIDv7 or
   UUIDv4 as a client-generated identifier (also usable as an idempotency key), and optionally map
   it to a server-assigned 64-bit ID on sync.

   </details>

10. Why not simply use the database's auto-increment and shard it with offsets?
    <details><summary>Answer</summary>

    It works for a few fixed shards, but changing the number of shards changes the step, the IDs
    are ordered only per shard, and every insert needs the database before the application knows
    the ID (no client-side batching, harder idempotency). It also ties ID generation to one
    database technology.

    </details>

### Variants to practice

1. **IDs must be strictly increasing in issue order across the whole fleet, because consumers use them
   as a global commit order, not merely k-sorted.**

   <details><summary>What changes</summary>

   No embedded generator can give this: section 6.5 shows k-sorted IDs invert within clock skew, and
   that already breaks the classic consumer, `SELECT ... WHERE id > :since_id`: a process whose
   clock is 10 ms behind writes ID 100 after the consumer has seen 101 and advanced its cursor, so
   100 is never read. But even a perfect sequencer is not enough, because **issue order is not
   commit order**: transaction A takes ID 100, transaction B takes 101 and commits first, the
   consumer reads 101, then A commits 100 behind the cursor. Two things are needed. (1) Order by
   **commit**: a timestamp oracle (Percolator's design, TiDB's PD) hands every transaction a
   `commit_ts` when it commits, from one leader that serves values from memory and persists only a
   high-water mark ahead of them (the reservation trick of section 6.3), so a new leader starts
   above anything the old one could have issued. (2) A **closed timestamp** (watermark): the store
   publishes a `ts` below which no further commit can appear (CockroachDB's closed timestamps,
   TiCDC's resolved ts), and consumers read only up to it, trading a safety lag (hundreds of ms to
   a few seconds) for never missing a row. Every write now takes a round trip to the oracle
   (~0.5 ms in-zone) and depends on it; batching concurrent requests into one RPC reaches 694,000/s,
   but nothing may prefetch values for later use. Across regions, strict order costs a
   cross-region round trip to the single leader, or a Spanner-style clock with bounded uncertainty
   and commit wait ([`consensus`](../consensus/) section 14). If you only need polling not to
   miss rows, keep the Snowflake IDs and re-read a window: `id > since_id − (lag bound)` and
   dedupe, with the lag bound covering clock skew plus the longest transaction.

   </details>

2. **IDs appear in public URLs, and a competitor must not learn creation time or volume from them.**

   <details><summary>What changes</summary>

   The layout of section 4 leaks both: `parse(id)` returns the millisecond, and sequence values and
   worker density reveal rates. Keep the Snowflake ID internally, because its time order is what
   makes B-tree inserts cheap (section 6.5), and expose a keyed encryption of it: a 64-bit block
   permutation (a Feistel network, as for the codes in [`01-url-shortener.md`](01-url-shortener.md))
   with cycle-walking (apply it again until the result is below $2^{63}$: a chance of 1/2 each time,
   so 2 steps on average, and still one-to-one because it only follows the permutation), so the
   public ID is still a positive 64-bit integer. Public-to-internal mapping is a decryption, no
   lookup table, but public IDs no longer sort, so cursors and "newest first" use the internal ID or
   an explicit timestamp, and the key becomes as critical as the data: losing it orphans every
   public link, and rotating it is a migration ([`security`](../security/) section 11). Random
   64-bit IDs are no alternative: the birthday bound of section 6.1 gives 2.7% at a billion IDs.

   </details>

3. **Generation moves into serverless functions: 50,000 short-lived instances start every second and
   each lives for seconds.**

   <details><summary>What changes</summary>

   Section 6.3 has every process acquire a worker id in etcd and leaves a dead owner's id unusable
   for up to its 60 s reservation, so ids in limbo reach 50,000 x 60 s = 3 M, 22 worker bits
   ($2^{21}$ = 2.1 M is too few), which leaves nothing for sequence or region in 63 bits. 50,000
   etcd transactions per second at startup are also far more than a coordination store should carry
   ([`consensus`](../consensus/) section 12). The decision flips from one generator per process to
   one per host: a host agent (or the ID service of section 3 with batched RPCs) owns the worker id
   and functions borrow IDs from it, which brings back the IPC or network hop the embedded design
   avoided. If 64 bits is not a hard constraint, UUIDv7 needs no coordination at all and is the
   simpler answer.

   </details>

4. **The IDs must last 300 years (archival records under legal retention), still in 64 bits.**

   <details><summary>What changes</summary>

   Section 6.2's lifetime $2^{T} u$ must reach 300 years, about $9.5 \times 10^{12}$ ms: 44
   timestamp bits at 1 ms (557 years) or **40 bits at 10 ms** (348 years; Sonyflake's 10 ms unit
   with 39 bits gives 174). At 1 ms the 3 extra bits come out of the sequence, leaving 4 bits (16
   per ms), far below the 100-per-ms bursts of section 2, so hot processes borrow future
   milliseconds constantly and hit the 2 s lead bound. At 10 ms the layout saves 1 bit: 8 sequence
   bits give 256 per 10 ms = 25,600/s per worker, still a quarter of the 100,000/s burst; reaching
   it needs 10 sequence bits (102,400/s), which leaves 10 worker bits (1,024 per region, fewer than
   the 1,500 live processes), so you either drop the region bits or generate per host (section 7). The principal answer names the bit budget as the
   decision: lifetime, generator count and per-generator rate cannot all grow inside 63 bits, and if
   all three must, the ID is 128 bits ([`partitioning`](../partitioning/) section 12).

   </details>

## 15. Real-world references

- **Twitter Snowflake:** *Announcing Snowflake*, Twitter Engineering blog, 2010, and the
  `twitter-archive/snowflake` repository: 41-bit milliseconds, 5-bit datacenter, 5-bit worker,
  12-bit sequence, served by a small Thrift service, built when tweet storage moved toward
  Cassandra. Tweet IDs later exceeded JavaScript's exact range, and the API added `id_str`.
  Summarized in [`partitioning/`](../partitioning/) case study 14.4.
- **Instagram:** *Sharding & IDs at Instagram*, Instagram Engineering blog, 2011: IDs generated by
  a PL/pgSQL function in each logical shard (41 bits time, 13 bits logical shard, 10 bits
  sequence). Case study 14.5 in [`partitioning/`](../partitioning/); toy: `instagram_id` in
  [`partitioning/ids.hpp`](../partitioning/ids.hpp).
- **Flickr:** Kellan Elliott-McCrea, *Ticket Servers: Distributed Unique Primary Keys on the
  Cheap*, Flickr engineering blog, 2010 (`TicketServer` in `ids.hpp`).
- **Discord:** developer documentation, "Snowflakes": 64-bit IDs with a millisecond timestamp
  since the Discord epoch (2015-01-01), internal worker and process ids, and an increment.
- **Sony:** `sonyflake` (open source): 39 bits of 10-ms time units, 8-bit sequence, 16-bit machine
  id derived by default from the private IP.
- **Meituan:** *Leaf* (2017 tech blog and open source): a segment mode (ranges leased from a DB
  with double buffering) and a Snowflake mode with ZooKeeper-assigned worker ids.
- **Standards:** RFC 9562 (IETF, 2024) defines UUIDv7 (48-bit Unix ms + random) alongside v4; the
  ULID spec (48-bit ms + 80 random bits, Crockford base32); MongoDB ObjectId (4-byte seconds,
  5-byte random, 3-byte counter).
- **Clocks:** Cloudflare, *How and why the leap second affected Cloudflare DNS*, 2017: code that
  assumed time never goes backwards failed on a negative duration. Google, *Time, technology and
  leaping seconds*, 2011: leap smearing. Lamport, *Time, Clocks, and the Ordering of Events in a
  Distributed System*, CACM 1978; Kulkarni et al., *Logical Physical Clocks*, OPODIS 2014 (HLC).
- **Spanner schema design** (Google Cloud documentation): avoid monotonically increasing primary
  keys; bit-reversed sequences as the remedy.
