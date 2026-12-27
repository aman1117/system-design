# Blob storage: storing exabytes with objects, chunks, dedup and erasure codes

Every photo, video, backup, log archive, ML checkpoint and build artifact you have ever stored
"in the cloud" lives in a blob store: a system that keeps trillions of immutable byte strings
behind a dumb `PUT`/`GET` interface and promises not to lose one in a hundred billion per year.
In this folder you build one from scratch: GF(256) field arithmetic, a Reed-Solomon codec that
rebuilds data from *any* k of n shards, Azure-style Local Reconstruction Codes, content-defined
chunking with a Gear rolling hash and FastCDC, a content-addressed and erasure-coded object
store with multipart upload, presigned URLs, scrubbing, repair and garbage collection, and the
Markov-chain math behind "11 nines". No S3 SDK, no ISA-L, no zfec: you see every line.

> **Prerequisite:** [`../estimation/`](../estimation/) (the back-of-the-envelope habit used in
> every section), [`../storage_engines/`](../storage_engines/) (what a single node does with
> bytes on disk), [`../partitioning/`](../partitioning/) (consistent and rendezvous hashing,
> used here for shard placement) and [`../replication/`](../replication/) (replicas and
> quorums: erasure coding is their storage-efficient cousin).
> **Used by:** [`../interviews/11-file-sync.md`](../interviews/11-file-sync.md) (Dropbox: chunking,
> dedup, resumable upload), [`../interviews/10-video-streaming.md`](../interviews/10-video-streaming.md)
> (segments, CDN, tiers), [`../interviews/27-instagram.md`](../interviews/27-instagram.md) (photo
> storage, Haystack), [`../interviews/09-web-crawler.md`](../interviews/09-web-crawler.md) (storing
> billions of pages), [`../interviews/28-ci-cd-platform.md`](../interviews/28-ci-cd-platform.md)
> (artifacts and caches, content addressing) and
> [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md).

<!-- maths -->
> **Maths for this module:** [Choices: combinations](https://github.com/aman1117/math/blob/main/counting/README.md#choices-combinations) (which disks fail) · [Finite fields](https://github.com/aman1117/math/blob/main/coding/README.md#finite-fields) (arithmetic on bytes) · [Polynomials through points](https://github.com/aman1117/math/blob/main/coding/README.md#polynomials-through-points) (the idea behind erasure coding) · [Reed-Solomon: any k of n](https://github.com/aman1117/math/blob/main/coding/README.md#reed-solomon-any-k-of-n) (any k of n) · [Linear equations and inverses](https://github.com/aman1117/math/blob/main/matrices/README.md#linear-equations-and-inverses) (decoding) · [Durability: failure against repair](https://github.com/aman1117/math/blob/main/reliability/README.md#durability-failure-against-repair) (eleven nines) · [The price of repair](https://github.com/aman1117/math/blob/main/coding/README.md#the-price-of-repair) (repair traffic) · [Cost models](https://github.com/aman1117/math/blob/main/units/README.md#cost-models) (the bill). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#blob_storage).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `gf256.hpp` | GF(256): log/exp tables over the primitive polynomial `0x11d`, `mul`/`div`/`inv`/`power`, the reference `mul_slow`, matrices (`mat_mul`, Gauss-Jordan `mat_inv`, `rank`, `vandermonde`, `cauchy`), whole shards (`mul_bytes`, `dot_shards`) with one table lookup per byte. |
| `reed_solomon.hpp` | `LinearCode` (encode = generator × data, decode = invert k surviving rows, `recoverable` = rank test), `ReedSolomon(k, m, kind)` (Cauchy, systematic Vandermonde, the non-MDS *naive* one), `LRC(k, l, r)` with `local_repair`, `split`/`join`, `recoverable_fraction`. |
| `chunking.hpp` | `fixed_chunks`, `gear_chunks` (Gear rolling hash), `fastcdc_chunks` (cut-point skipping, normalized chunking), `rabin_chunks` (48-byte window), a text corpus, `edit` and `dedup_stats`. |
| `durability.hpp` | `Scheme`, exact `mttdl` of the failure/repair Markov chain (a recursion that only adds positive numbers, so it loses no digits), closed-form `mttdl_approx`, `annual_loss`/`nines`, Monte-Carlo `simulate_mttdl`, `mttr_hours`, `simultaneous_loss_prob` (random vs copyset placement), and zone placement: `az_cap`, `az_extra_failures` vs `brute_az_extra_failures`, `cross_az_repair_reads`, `degraded_read_amplification`, `cross_az_read_fraction`. |
| `object_store.hpp` | `DataNode` (can `fail()`, have an `outage()` or `corrupt()`), `ChunkStore` (SHA-256 content addressing, RS(4,2) shards placed by rendezvous hashing, optional `zones` with a per-AZ shard cap, `zone_outage`, cross-AZ repair accounting and `read_data_shard` for degraded range reads, CRC32 per shard, end-to-end verify, `scrub`, `repair`, refcounts, grace-period `gc`), `ObjectStore` (buckets, flat keys, `put_object` = `stage` + `commit`, range `get_object`, `list_objects` with delimiter, versioning, `If-None-Match`, multipart upload, presigned URLs, lifecycle), and the S3 tier price table `TIERS`. |
| `gf256.cpp`, `reed_solomon.cpp`, `chunking.cpp`, `durability.cpp`, `object_store.cpp` | One small program per header. It runs the code above and prints the numbers quoted in this README. |
| `blob_check.cpp` | 40 checks in under a second: GF(256) exhaustively, RS any-k-of-n exhaustively for RS(4,2)/RS(6,3) and all 1,001 patterns of RS(10,4), LRC's 86%, CDC resynchronisation, dedup/refcount/GC against mark-and-sweep, multipart, node loss, bit rot, the GC race, presigned URLs, Markov vs closed form vs Monte Carlo, AZ-aware placement, AZ-loss margin vs brute force, cross-AZ repair and degraded reads; negative controls for naive RS, fixed chunking, GC without a grace period and zone-blind placement. |
| `rs_visual.cpp` | Terminal walkthrough: 23 bytes into 4 data shards, the 6x4 generator, one parity byte by hand, two nodes die, invert the 4x4 survivor matrix, rebuild byte by byte, a third loss fails cleanly. |
| `make_figures.cpp` → `images/` | Draws the 8 figures in this README from the code above (~2 s). |

### Suggested order

1. Read sections 1–3 (why objects, the architecture, what durability means). Run
   `./run blob_storage/durability` and see which schemes in its first table reach 11 nines.
2. Read section 4, run `./run blob_storage/gf256` and read `gf256.hpp` top to bottom
   (about 260 lines).
3. Run `./run blob_storage/rs_visual` and press Enter through the 8 steps; then read
   section 5 and `reed_solomon.hpp`. Run `./run blob_storage/reed_solomon`.
4. Read section 6 (LRC). Run `./run blob_storage/reed_solomon` again and look at the LRC
   lines at the bottom.
5. Read sections 7–8, run `./run blob_storage/chunking` and compare the fixed and CDC
   columns.
6. Read sections 9–11 with `object_store.hpp` open; run `./run blob_storage/object_store`.
7. Run `./run blob_storage/blob_check`: every claim so far, checked.
8. Read sections 12–15 (small files, tiers and cost, integrity, CDN and video).
9. Read the case studies (16) and the principal lens (17), then answer the interview
   questions out loud (19) and do the exercises (20).

Every program here runs in less than a second (the first time, `./run` also compiles it). To
redraw the pictures: `./run blob_storage/make_figures` (~2 s). The programs write no other
files, and nothing in this folder needs the network.

---

## 1. Blocks, files and objects: why object storage won

**The problem.** You need to store 10 PB of user photos. A single file server tops out at a
few hundred TB; a distributed POSIX file system has to keep directories, renames, locks,
partial overwrites and `fsync` semantics consistent across thousands of machines, and every
one of those features is a coordination cost you pay on every operation. Photos need none of
it: they are written once, read many times, never edited in place, and found by an ID.

There are three storage abstractions, and they differ in what the *interface* promises:

| Abstraction | Interface | Consistency unit | Scale-out story | Examples | Use when |
|---|---|---|---|---|---|
| **Block** | read/write 4 KiB blocks at an offset of a virtual disk | the block; the file system on top adds structure | one volume per VM, replicated underneath | EBS, Azure Disk, Persistent Disk, iSCSI, Ceph RBD | a database or file system needs a raw disk |
| **File** | POSIX: open, seek, partial write, rename, directories, locks | the file and the directory tree | hard: the namespace is a shared mutable tree | NFS, SMB, EFS, Lustre, CephFS, HDFS (almost POSIX) | legacy apps, shared home directories, HPC scratch |
| **Object** | `PUT key bytes`, `GET key [range]`, `DELETE key`, `LIST prefix` | the whole object, written atomically | easy: a flat key space partitions like any key-value store | S3, Azure Blob, Google Cloud Storage, Ceph RGW, MinIO | anything written once and read by ID: media, backups, logs, data lakes, artifacts |

Object storage won the "bulk bytes" market because of three restrictions, each of which
removes a hard distributed-systems problem:

1. **Immutable whole-object writes.** The classic S3 API has no "write bytes 100–200 of this
   object": you replace the object. So a chunk, once written, never changes, and every layer
   below (replication, erasure coding, caching, CDN, dedup) can treat data as immutable. No
   cache invalidation for the bytes themselves, only for the small `key -> version` pointer.
2. **A flat namespace.** `photos/2024/cat.jpg` is one string, not three nested directories.
   "Folders" are an illusion produced by listing with a delimiter
   (`list_objects` with the delimiter `/` in `object_store.hpp`). A rename of a "directory" with a million objects is
   a million copies, and that is the price of never having to lock a directory tree.
3. **HTTP and coarse operations.** A request moves kilobytes to gigabytes, so per-request
   overheads of a few milliseconds are fine, and the protocol works through every proxy, CDN
   and browser on earth.

**When not to use it.** Small random updates (database pages, logs read while written),
low-latency metadata operations (atomic rename, `ls -R` over millions of files) and POSIX
applications you cannot change. Data lakes (Parquet plus Iceberg or Delta) are the interesting
middle: they rebuild atomic commits *on top of* immutable objects with a small metadata log,
the metadata/data split of section 2.

## 2. The architecture: a metadata service, a data plane and background jobs

**The problem.** Metadata and data have opposite shapes. Metadata (bucket, key, version,
size, ETag, ACL, and the list of chunks that hold the bytes) is tiny, hot, and needs strong
consistency: two clients racing to overwrite `cat.jpg` must agree on the winner. Data is
huge, cold on average, immutable, and only needs to be durable. Scaling them together means
paying strong-consistency prices for petabytes. So every real object store splits them.

```mermaid
flowchart LR
    C["Client / SDK"] --> CDN["CDN edge cache"]
    C --> FE["Front end<br/>auth, signatures, rate limits"]
    CDN --> FE
    FE --> MD["Metadata service<br/>bucket + key to version to manifest<br/>partitioned, strongly consistent"]
    FE --> PL["Placement<br/>which nodes hold chunk X"]
    FE --> DN1["Storage node 1"]
    FE --> DN2["Storage node 2"]
    FE --> DN3["Storage node N"]
    subgraph BG["Background jobs"]
        RP["Repair<br/>rebuild lost shards"]
        SC["Scrubber<br/>verify checksums"]
        GC["Garbage collector<br/>unreferenced chunks"]
        LC["Lifecycle<br/>tier transitions, expiry"]
    end
    BG --> MD
    BG --> DN1
    BG --> DN2
    BG --> DN3
```

Walk through it with `object_store.hpp` open:

- **Front end** (stateless): authentication, presigned URLs (`verify_presigned`), rate limits,
  chunking and checksumming the stream.
- **Metadata service**: a partitioned, replicated key-value store
  ([`../partitioning/`](../partitioning/), [`../consensus/`](../consensus/)). In the toy, the
  `buckets` map: `bucket -> key -> versions`, each version holding a *manifest*, the list of its
  chunks as `{digest, size}`; a PUT commits with one conditional write (`commit`).
- **Placement**: rendezvous hashing (`ChunkStore::place`): rank nodes by `hash(chunk, node)`,
  take the top n; no central table, and a dead node only moves its own shards. Real systems add
  failure-domain constraints (one shard per rack or zone) and weights; Ceph's CRUSH is the
  best-known published version.
- **Storage nodes**: dumb stores of immutable, checksummed shards (`DataNode`).
- **Background jobs**: repair, scrubbing, GC and lifecycle (`repair`, `scrub`, `gc`,
  `apply_lifecycle`): the part interviews forget and operators live in.

A PUT is **stage then commit**: the bytes go to the data plane first, the metadata pointer
flips last. If the client dies in between, you have orphaned chunks (the GC's job), never a
visible object pointing at missing bytes.

```mermaid
sequenceDiagram
    participant C as Client
    participant F as Front end
    participant D as Storage nodes
    participant M as Metadata service
    C->>F: PUT /photos/cat.jpg (bytes, checksum)
    F->>F: chunk with CDC, SHA-256 each chunk
    F->>M: which chunk digests already exist?
    M-->>F: 37 of 41 exist (dedup)
    F->>D: write 4 new chunks as RS shards on 6 nodes each
    D-->>F: shards durable (fsync)
    F->>M: commit key to new version with a manifest of 41 digests
    M-->>F: committed (now visible to every reader)
    F-->>C: 200 OK, ETag
```

**The metadata is itself a big database.** AWS has said publicly that S3 holds more than
100 trillion objects (S3's 15th-birthday post, 2021). At even 500 bytes of metadata per object
that is $10^{14} \times 500\text{ B} = 50$ PB of metadata, which is far beyond one machine and
is why the metadata tier is a sharded, replicated, strongly consistent store in its own
right. It is partitioned by key, so S3 documents per-prefix request-rate guidance (3,500 writes
and 5,500 reads per second per partitioned prefix) and splits hot prefixes automatically.

**Listing** is a range scan over sorted keys (`list_objects` pages by `start_after`), so the
key index needs ordered iteration, not just hashing. **When not to split:** a single box (MinIO,
a NAS) can keep metadata in its file system; the split pays off once metadata QPS and data
bandwidth grow on different curves.

## 3. Durability: what "11 nines" actually means

**The problem.** Disks die. Backblaze's public drive statistics put the fleet-wide annualized
failure rate (AFR) of hard drives at roughly 1–2% per year. With a million disks that is
tens of thousands of dead disks a year, dozens per day. Durability is a race: can you rebuild
the lost copies before enough *other* copies die?

**Definitions.** *Durability* is the probability that a stored object is not lost over a
period (usually a year). *Availability* is the probability that you can read it right now.
They are different: an outage of a whole region destroys availability for hours but not
durability. Amazon S3 is designed for 99.999999999% (11 nines) durability of objects over a
year; for years its FAQ put it like this: store 10,000,000 objects and you can on average expect to
lose a single object once every 10,000 years ($10^7$ objects $\times 10^{-11}$/year $= 10^{-4}$
objects per year). That is a design target from a model, not a measured loss rate.

**The model.** One stripe of $n$ shards (replicas, or $k + m$ coded shards) survives any $f$
simultaneous losses. A disk with a constant failure rate $\lambda$ survives $t$ hours with
probability $e^{-\lambda t}$. One year is 8,766 hours, so $1 - e^{-8766\lambda} = \text{AFR}$,
which gives $\lambda = -\ln(1 - \text{AFR}) / 8766$ per hour. A lost shard is rebuilt at rate
$\mu = 1/\text{MTTR}$ (MTTR = mean time to repair). With $i$ shards lost, the next failure comes
at rate $(n - i)\lambda$ and a repair at rate $i\mu$ (parallel rebuilds): when several independent
clocks run, the first one rings at the sum of their rates. Two disks that each fail once per 100
h, for example, give a first failure after 50 h on average. For 3x replication ($n = 3$, $f = 2$):

```mermaid
stateDiagram-v2
    S0: 0 lost
    S1: 1 lost
    S2: 2 lost
    LOSS: data loss
    S0 --> S1: 3 lambda
    S1 --> S0: mu
    S1 --> S2: 2 lambda
    S2 --> S1: 2 mu
    S2 --> LOSS: lambda
```

The mean time to data loss (MTTDL) is the expected time to reach the absorbing state. For **2
replicas**, let $T_i$ be the expected time to loss from state $i$. In state 0 you wait
$1/(2\lambda)$ hours for the first failure. In state 1 you wait $1/(\lambda + \mu)$ hours for
whatever comes first, and with probability $\mu/(\lambda + \mu)$ that is the repair, which takes
you back to state 0:

```math
T_0 = \frac{1}{2\lambda} + T_1, \qquad
T_1 = \frac{1}{\lambda + \mu} + \frac{\mu}{\lambda + \mu} T_0
```

Put the second equation into the first and collect the $T_0$ terms:

```math
T_0 \cdot \frac{\lambda}{\lambda + \mu} = \frac{1}{2\lambda} + \frac{1}{\lambda + \mu}
= \frac{3\lambda + \mu}{2\lambda(\lambda + \mu)}
\quad\Longrightarrow\quad
\text{MTTDL} = T_0 = \frac{3\lambda + \mu}{2\lambda^2}
```

`mttdl` in `durability.hpp` does this for any scheme. It adds up the expected time of every climb
from $i$ to $i + 1$ lost shards, and it only adds and multiplies positive numbers. That matters:
repairs are ~100,000 times faster than failures, so solving the equations by elimination subtracts
numbers that are almost equal, and in normal floating point the answer for RS(10,4) with a repair in 6 h
would be mostly rounding error: wrong by 85%, or by 71% with the same code if the processor calculates
$x \cdot y + z$ with one rounding instead of two
([why](https://github.com/aman1117/math/blob/main/numerics/README.md#rounding-errors-that-grow)).
The check confirms the closed form for 2 replicas to $10^{-9}$, and a Monte-Carlo run of
the same chain gives 442,779 h where the exact value is 447,239 h (3x replication, failure-prone
disks). The difference is $z = -0.55$ standard errors (one standard error is 8,100 h for these
3,000 runs), and up to 3 of them is ordinary noise.

For an MDS code with $\lambda \ll \mu$, data is lost on the most likely path: straight up, without
a repair. Take 3 replicas. State 0 is left at rate $3\lambda$. In state 1 a repair is far more
likely than a failure, so the next event is a failure with probability about $2\lambda/\mu$. In
state 2 it is the last failure with probability about $\lambda/(2\mu)$. So data is lost at the
rate $3\lambda \cdot \frac{2\lambda}{\mu} \cdot \frac{\lambda}{2\mu} = 3\lambda^3/\mu^2$, and
MTTDL is one over that. The same product for any $n$ and $f$ gives

```math
\text{MTTDL} \approx \frac{f! \mu^{f} (n-f-1)!}{n! \lambda^{f+1}},
\qquad
P(\text{loss in a year}) = 1 - e^{-8766/\text{MTTDL}}
```

(within 0.05% of exact). The second formula holds because losses are rare and a stripe that has
survived so far is as good as new; for a tiny $x$, $1 - e^{-x} \approx x$, so the yearly loss is
simply 8,766 h divided by MTTDL.

**One more parity shard multiplies MTTDL by about $\frac{f+1}{n+1} \cdot \frac{\mu}{\lambda}$**
(divide the formula for $n + 1$ shards and $f + 1$ losses by the one for $n$ and $f$). At AFR 2%
($\lambda = 2.30 \times 10^{-6}$/h) and MTTR 6 h, $\mu/\lambda \approx 72{,}000$. The fraction
matters for wide stripes: from RS(10,3) to RS(10,4) it is 4/14, so the gain is ~20,700.

**Counting nines.** A yearly loss probability of $10^{-N}$ is a durability of $N$ nines, so the
number of nines is $-\log_{10} P$: 0.001 is 3 nines, and the gain of ~20,700 above is 4.3 nines
per parity shard. Worked example, 3x replication:
$\mu^2 / (3\lambda^3) = 0.0278 / (3.67 \times 10^{-17}) = 7.6 \times 10^{14}$ h, so
$P = 8766 / (7.6 \times 10^{14}) = 1.16 \times 10^{-11}$ per stripe-year: **10.9 nines**. With a
realistic MTTR per scheme (20 TB disks, 100 helpers at 50 MB/s, 30 min to detect; section 5
explains why coded stripes repair slower), `./run blob_storage/durability` prints:

| Scheme | Overhead | Tolerates | MTTR | MTTDL (years) | Nines per stripe-year |
|---|---|---|---|---|---|
| 2x replication | 2.00x | 1 | 1.6 h | $6.7 \times 10^{6}$ | 6.8 |
| 3x replication | 3.00x | 2 | 1.6 h | $1.2 \times 10^{12}$ | 12.1 |
| RS(6,3) | 1.50x | 3 | 7.2 h | $2.2 \times 10^{13}$ | 13.3 |
| RS(10,4) | 1.40x | 4 | 11.6 h | $9.7 \times 10^{15}$ | 16.0 |
| RS(17,3) | 1.18x | 3 | 19.4 h | $2.9 \times 10^{10}$ | 10.5 |
| LRC(12,2,2) | 1.33x | 3 (+86% of 4) | 8.0 h | $7.8 \times 10^{12}$ | 12.9 |

![Overhead vs durability](images/overhead_vs_durability.svg)

**What to look at:** at the same 6 h MTTR, RS(10,4) gets 17.1 nines at 1.4x while 3x
replication gets 10.9 at 3.0x, and 4x replication (15.7 nines at 4.0x) loses to RS(12,4) (16.8
at 1.33x). RS(4,2) tolerates 2 losses like 3x replication but has 6 shards that can fail, not
3, so it scores lower (9.6 vs 10.9): the number of things that can break matters too.

![Durability vs MTTR](images/durability_vs_mttr.svg)

**What to look at:** each line has slope $-f$ on these log axes: 10 times the MTTR multiplies the
yearly loss by $10^f$, which costs $f$ nines. Going from a 1-hour to a 1-day repair (24x) costs
$f \log_{10} 24 = 1.38f$ nines: 2.8 for 3x replication (12.5 → 9.7) and 5.5 for RS(10,4) (20.2 →
14.7). Halving the MTTR cuts the losses $2^f$ times (4 times for 3 copies, 16 times for RS(10,4)).
That is almost as good as disks that fail half as often ($2^{f+1}$ times), and it is cheaper: spread
each disk's data over many peers so a hundred disks rebuild it in parallel.

**Per stripe is not per fleet.** $10^9$ stripes at 10.9 nines lose *some* stripe with probability
$10^9 \times 1.16 \times 10^{-11} \approx 0.012$, 1.2% per year; "11 nines per object" needs
margin at the stripe level.

**The model's blind spot: correlated failures.** Real losses come from events that kill many
disks at once: a rack's power, a bad firmware push, an operator command (the S3 2017 case
study in section 16). Placement decides how bad it is:

![Correlated failures](images/correlated_failures.svg)

**What to look at:** kill 10 of 1,000 nodes at once. With 3 replicas on *random* node triples and
10 million stripes, some stripe loses all its replicas with probability 0.9993 (7% even with
100,000 stripes). Why: write $\binom{a}{b}$ for the number of ways to choose $b$ of $a$ things.
All 3 nodes of a stripe are among the 10 dead ones with probability
$p = \binom{10}{3}/\binom{1000}{3} = 120 / (1.7 \times 10^8) = 7.2 \times 10^{-7}$, and at least
one of $10^7$ stripes is hit with probability $1 - (1 - p)^{10^7} = 0.9993$. With *copysets* (333
fixed groups of 3; each stripe lives on one group) it is only about $333p = 0.00024$, because only
333 of the $1.7 \times 10^{8}$ possible triples hold data. The cost: only 2 partners can rebuild a
dead node, so repair is slower; real systems tune a "scatter width" in between (Cidon et al.,
USENIX ATC 2013). The Markov chain sees none of this.

**Availability zones: placement, repair and degraded reads.** An AZ (a building or campus
with its own power and network) is the correlated failure you *plan* for: S3 Standard is
documented to store data across at least three AZs. With replication it is easy (one replica
per AZ). With an erasure-coded stripe you must spread the $n$ shards so that no AZ holds more
than $m$ of them; evenly spread, an AZ holds $\lceil n/z \rceil$, so

```math
\text{survive an AZ loss plus } d \text{ more failures} \iff m \ge \left\lceil \frac{k+m}{z} \right\rceil + d
\quad\Longrightarrow\quad \frac{n}{k} \ge \frac{z}{z-1} \quad \text{for } d = 0
```

(For $d = 0$: $m \ge n/z$ gives $k = n - m \le n(1 - 1/z)$, and then $n/k \ge z/(z-1)$.)

1.5x is the floor with three AZs, 1.33x with four. RS(6,3) over 3 AZs (3 shards each) survives
an AZ, but with **zero margin**: during the outage the stripe is effectively RS(6,0), and one
more disk failure loses data. RS(10,4) at 1.4x cannot be spread over 3 AZs at all (5 shards in
some AZ > 4).

```mermaid
flowchart LR
    subgraph AZ1["AZ 1"]
        A["d0 d1 p0"]
    end
    subgraph AZ2["AZ 2"]
        B["d2 d3 p1"]
    end
    subgraph AZ3["AZ 3"]
        C["d4 d5 p2"]
    end
    R["Rebuild d0 in AZ 1:<br/>2 local helpers + 4 cross-AZ"] --> A
    B -->|"2 shards"| R
    C -->|"2 shards"| R
```

`ChunkStore` with `zones = 3` keeps the per-AZ cap in `place` and `repair`, and
`./run blob_storage/durability` prints the costs (3 AZs, evenly spread):

| Scheme | Overhead | Per AZ | After an AZ loss | Cross-AZ shard reads per repaired shard | Range read during AZ outage | Healthy GET bytes from other AZs |
|---|---|---|---|---|---|---|
| 3x replication | 3.00x | 1 | survives +1 more | 1 | 1.00x | 0% (local replica) |
| RS(4,2) | 1.50x | 2 | +0 | 3 | 2.00x | 67% |
| RS(6,3) | 1.50x | 3 | +0 | 4 | 2.67x | 67% |
| RS(10,4) | 1.40x | 5 | **loses data** | | cannot be decoded | 67% |
| RS(6,6) | 2.00x | 4 | +2 | 3 | 2.67x | 67% |

Three costs follow, each measured by `blob_check.cpp` section 6:

- **Repair crosses AZs.** A replacement shard must stay in the dead shard's AZ (the others are
  at the cap), which has only $n/z - 1$ surviving helpers, so $k - (n/z - 1)$ of the $k$ reads
  cross AZs: 4 of 6 for RS(6,3) (measured: 168,000 of 252,000 helper bytes). A dead 20 TB disk
  costs 80 TB of cross-AZ reads, \$1,600 at \$0.02/GB; at 2% AFR a 10,000-disk fleet loses 200
  disks a year, ~\$320k/year, before counting the bandwidth it steals from users.
- **Every GET crosses AZs.** The $k$ data shards are spread over all AZs, so a healthy full read
  fetches $1 - 1/z$ = 67% of its bytes from other AZs (replication reads the local copy): reading
  1 PB a month moves ~670 TB cross-AZ, ~\$13k/month if you pay for it. Same-region object stores
  do not bill you for it, but someone pays for the links.
- **Degraded reads during an AZ outage.** A range read inside a data shard that sits in the dead
  AZ must decode from $k$ survivors. With probability $1/z$ the shard is in the dead AZ and the
  read costs $k$ shards, otherwise 1: on average $\frac{k}{z} + 1 - \frac{1}{z} = 1 + (k-1)/z$ shard
  reads, 2.67x for RS(6,3) (measured exactly by `read_data_shard`), with the latency of the slowest
  of $k$.

The negative control places the same RS(6,3) chunks by zone-blind rendezvous hashing: some chunks
get 4 shards in one AZ and 10-16 of 60 chunks become unreadable in each AZ outage. That is what
counting predicts: a chunk uses 9 of the 12 nodes, and all 4 nodes of a given AZ are among them
with probability $\binom{8}{5}/\binom{12}{9} = 56/220$, 25%, so about 15 of 60. Facebook's f4
(section 16) took the other route for whole-datacenter loss: RS(10,4) inside a datacenter plus an
XOR of two datacenters' volumes stored in a third.

**When not to chase nines.** Past ~12 nines per stripe the model's error bars (correlated
failures, bugs, operators) dominate. Spend the next dollar on failure domains, a second region,
versioning or object lock, and tested restores, not on a 5th parity shard.

## 4. Finite fields: arithmetic on bytes that you can divide

**The problem.** Erasure coding is linear algebra (parity = matrix × data; recovery = solve for
the missing data), and solving needs division. Arithmetic modulo 256 is not a field:
$2 \times 128 \equiv 0$, so 2 has no inverse. You need 256 elements, one per byte, with
$+, -, \times, \div$ obeying the usual rules: the finite field GF($2^8$).

**The construction.** A byte $b_7 \dots b_0$ is the polynomial $b_7 x^7 + \dots + b_0$ over
$\lbrace 0, 1 \rbrace$. **Addition** is XOR (no carries; $a + a = 0$, so subtraction is XOR too).
**Multiplication** multiplies polynomials and reduces modulo an irreducible degree-8 polynomial,
here $x^8 + x^4 + x^3 + x^2 + 1$ (`0x11d`, the usual storage choice). By hand: 3 is `0b11`, the
polynomial $x + 1$, and $(x + 1)(x + 1) = x^2 + x + x + 1 = x^2 + 1$, because $x + x = 0$. That is
`0b101`, so $3 \cdot 3 = 5$. When a product reaches degree 8, XORing the polynomial into it brings
it back below degree 8.

*Irreducible* means that the polynomial does not factor into smaller ones, like a prime number.
Then a product is 0 only if one of its factors is 0. So multiplying by some $a \ne 0$ sends
different bytes to different bytes: if $ab = ac$, then $a(b + c) = 0$, so $b = c$. The 256
products are therefore all 256 bytes, and the $b$ with $a \cdot b = 1$ is the inverse of $a$.
`mul_slow` is the definition, line for line:

```cpp
// gf256.hpp
constexpr int mul_slow(int a, int b) {
    int result = 0;
    while (b) {
        if (b & 1) result ^= a;
        a <<= 1;
        if (a & 0x100) a ^= POLY;
        b >>= 1;
    }
    return result;
}
```

**Log tables make it three lookups** (two logarithms and one power). `0x11d` is *primitive*: the powers $2^0, \dots, 2^{254}$ are
all 255 non-zero bytes, and $2^{255} = 1$ starts the list again, so exponents add modulo 255. The
first ones are 1, 2, 4, 8, 16, 32, 64, 128, 29, 58, 116, 232 (`./run blob_storage/gf256` prints
them): after 128 comes $x^8$, which reduces to 29. So every non-zero $a = 2^{\log a}$ and

```math
a \cdot b = 2^{\log a + \log b}, \qquad a^{-1} = 2^{255 - \log a}
```

`build_tables` fills `EXP` (doubled to 512 entries to skip the `mod 255`) and `LOG`.
`./run blob_storage/gf256` prints `0x57 * 0x83 = 0x31` both ways and `inv(0x57) = 0x61`. For whole
shards, `MUL_TABLE` holds all 65,536 products. To multiply a shard by $c$, `add_scaled` looks up
each byte in row $c$ (256 bytes, small enough for the fastest cache) and XORs it into the result:
one core encodes 1 MB with RS(10,4) in about 1 ms. Production libraries (Intel ISA-L, Backblaze's
Java library, klauspost/reedsolomon) do the same lookups 16 or 32 at a time with SIMD shuffles, at
gigabytes per second per core: erasure coding is disk- and network-bound, not CPU-bound.

**What the check proves.** Table multiply equals `mul_slow` on all 65,536 pairs; every non-zero
byte has an inverse; 2 has 255 distinct powers; and distributivity holds for all $256^3$ triples,
checked in 65,536 steps because $x \mapsto a x$ distributes over XOR exactly when $a \cdot b$
equals the XOR of $a \cdot 2^j$ over the set bits of $b$. For example
$a \cdot 5 = a \cdot 4 \oplus a \cdot 1$, because 5 is `0b101`; if every product splits over its
bits like this, $a(b + c) = ab + ac$ follows by regrouping the bits. With the AES polynomial
`0x11b` (irreducible but not primitive, exercise 1), 2 generates only 51 elements and the tables
disagree with the definition on 62,220 pairs.

**When not to use GF(256).** At most 256 shards per stripe (wider codes use GF($2^{16}$)); pure
XOR codes (RAID-5, LRC's local parities) need no multiplication at all.

## 5. Reed-Solomon: any k of n shards rebuild the data

**The problem.** 3x replication survives 2 losses at 200% extra storage: billions of dollars of
disks at exabyte scale. You want the same protection for a fraction of the overhead.

**The idea.** Cut the data into $k$ equal shards and add $m$ parity shards so that **any $k$ of
the $n = k + m$ shards determine the data**: survive any $m$ losses at overhead $n/k$ (RS(10,4): 4
losses at 1.4x). That "any k" property is called **MDS** (maximum distance separable), and it is
optimal: $k$ shards of information cannot come from fewer than $k$ shards. The smallest example is
2 data shards and one parity $p = d_0 \oplus d_1$: if $d_1$ is lost, $d_1 = p \oplus d_0$.

**As linear algebra.** Shard $i$ is $s_i = \sum_j G_{ij} d_j$ (bytewise, in GF(256)) for an
$n \times k$ *generator matrix* $G$ whose top $k$ rows are the identity (**systematic**: data
shards are stored as-is, so healthy reads never decode). Any $k$ survivors are $k$ equations in
the $k$ unknown data shards, $s_S = G_S d$, and they have exactly one solution when the matrix
$G_S$ is *invertible*, that is when some matrix $G_S^{-1}$ undoes it: $d = G_S^{-1} s_S$. So the
code is MDS exactly when **every $k \times k$ submatrix of $G$ is invertible**.

```cpp
// reed_solomon.hpp, LinearCode::decode (abridged)
const auto rows = choose_rows(available);  // k independent survivors, data rows first
for (const int i : *rows) {
    surviving_rows.push_back(generator[i]);
    inputs.push_back(shards.at(i));
}
const Matrix decode_matrix = gf256::mat_inv(surviving_rows);
for (const int j : missing) data[j] = gf256::dot_shards(decode_matrix[j], inputs);
```

**Choosing G.** *Vandermonde*: $V_{ij} = x_i^j$ with distinct points $x_i$. Any $k$ rows form an
invertible matrix: a square matrix is invertible when no mix of its columns gives zero, and a mix
of these columns is a polynomial of degree below $k$, evaluated at $k$ different points. Only the
zero polynomial has $k$ roots. Make it systematic with $G = V V_{\text{top}}^{-1}$
(right-multiplying by an invertible matrix keeps "any k rows independent"). *Cauchy*:
$C_{ij} = 1/(x_i + y_j)$ with all $x$'s and $y$'s distinct; *every* square submatrix is
invertible, so $G = [I; C]$ is MDS directly: each surviving data shard removes its own unknown,
and what is left to solve is a square block of $C$ (the default in `ReedSolomon` and `rs_visual`).

**The famous mistake.** "Identity on top of raw Vandermonde rows" (the kind `"naive"`) is *not*
MDS: submatrices mixing identity and Vandermonde rows can be singular (not invertible). It happens
to work for RS(4,2) and RS(6,3), but for RS(10,4) **15 of the 1,001 four-loss patterns are
unrecoverable**. One of them is the loss of data shards 0, 1, 2 and 4. The four parity rows, at
the points 10, 11, 12 and 13, must then separate the columns $x^0, x^1, x^2$ and $x^4$. They
cannot: $(x + 10)(x + 11)(x + 12)(x + 13) = x^4 + 19x^2 + 18x + 145$ has no $x^3$ term (its
coefficient is $10 \oplus 11 \oplus 12 \oplus 13 = 0$), so a mix of just these four columns is
zero in all four rows. Plank's widely used 1997 RS tutorial for storage had an error of this kind
in its matrix construction, corrected by Plank and Ding (technical report 2003, published 2005).
The check keeps the naive matrix as a negative control.

**By hand, one byte** (`./run blob_storage/rs_visual`, RS(4,2), message
`Erasure codes save $$$!`). Parity row `[71, 167, 122, 186]` times byte 0 of the data shards
`[69, 101, 115, 32]`:

```math
P_0[0] = 71\cdot 69 \oplus 167 \cdot 101 \oplus 122 \cdot 115 \oplus 186 \cdot 32
= 86 \oplus 234 \oplus 109 \oplus 222 = 15
```

each product one lookup (e.g. $71 \cdot 69 = \text{EXP}[253 + 221] = 86$). Lose $D_1$ and $P_0$,
invert the $4 \times 4$ block of survivors $D_0, D_2, D_3, P_1$; row $D_1$ of the inverse,
`[166, 210, 245, 4]`, times `[69, 115, 32, 213]` gives $246 \oplus 43 \oplus 203 \oplus 115 = 101$
= `'e'`. The check proves it exhaustively: all 15 (RS(4,2)) and 84 (RS(6,3)) $k$-subsets
rebuild random data for both constructions, all 1,001 RS(10,4) patterns are full rank, and all
126 four-loss patterns of RS(6,3) raise `DecodeError` instead of returning garbage.

**The cost nobody mentions first: repair traffic.** A lost replica is rebuilt by copying it; a
lost RS shard by reading $k$ shards: **$k$ bytes over the network per byte rebuilt**. A dead
20 TB disk under RS(10,4) means 200 TB of reads.

![Repair traffic](images/repair_traffic.svg)

**What to look at:** left, TB read per TB rebuilt: 1 for replication, 10 for RS(10,4), 17 for
RS(17,3), 6.75 on average for LRC(12,2,2). Right, with 100 helpers reading 50 MB/s each, a
20 TB disk takes 1.1 h to rebuild with replication, 11.1 h with RS(10,4) and 18.9 h with
RS(17,3): a longer vulnerability window (section 3), repair traffic competing with users, and
slow *degraded reads* (a read of a shard on a dead node decodes from $k$ others). Spread over
availability zones, most of those $k$ reads also cross AZs (section 3: 4 of 6 for RS(6,3) over
three AZs).

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| 3x replication | full copies in 3 failure domains | fast reads, writes and repair | 3x storage | hot data, small objects, metadata, fresh writes |
| RS(6,3) (HDFS's default EC policy) | 6 data + 3 parity | 1.5x, tolerates 3 | 6x repair reads, 9 failure domains | warm data in one cluster |
| RS(10,4) (Facebook f4, HDFS-RAID) | 10 + 4 | 1.4x, tolerates 4 | 10x repair, wide stripes | large warm/cold blobs |
| RS(17,3) (Backblaze) | wide stripe | 1.18x | 17x repair, 20 machines per stripe | cold data, strong ops |
| LRC(12,2,2) (Azure) | RS + XOR local groups | 6-read repair at 1.33x | not MDS | big clouds' default |

Encoding 1 MB takes 0.5–2 ms on one core for all of these (`./run blob_storage/reed_solomon`).

**When not to erasure-code.** Small objects (a 4 KB object as 14 shards of ~400 bytes costs 14
I/Os and 14 index entries), hot objects (degraded reads decode), and latency-critical writes.
The standard pattern is **replicate on write, erasure-code later**: new data lands replicated,
a background job packs it into large extents, codes them and drops the replicas (Haystack → f4,
section 16).

## 6. Local Reconstruction Codes: making the common case cheap

**The problem.** Most repairs are of a *single* lost shard, yet RS reads $k$ shards for each,
because it is optimized for the worst case.

**The idea (Azure, Huang et al., USENIX ATC 2012).** Split the $k$ data shards into $l$ groups
with one XOR parity each, plus $r$ global parities. LRC(12,2,2): 2 groups of 6, 16 shards,
overhead 1.33x like RS(12,4).

```math
L_0 = d_0 \oplus \dots \oplus d_5, \qquad
L_1 = d_6 \oplus \dots \oplus d_{11}, \qquad
G_t = \sum_{j=0}^{11} \alpha_j^{t+1} d_j \quad (t = 0, 1)
```

A lost data shard or local parity is the XOR of the other 6 members of its group
(`LRC::local_repair`): **6 reads instead of 12**.

![LRC vs RS](images/lrc_vs_rs.svg)

**What to look at:** left, the price: LRC(12,2,2) recovers every pattern of up to 3 lost shards
but only **86.2% (1,568 of 1,820) of 4-loss patterns**, the 86% the Azure paper reports, while
RS(12,4) recovers all. Right, the gain: 6 reads instead of 12 for 14 of the 16 shards.

**Which 4-loss patterns die, and why that is optimal.** Enumerating the 252 failures with
`recoverable` gives exactly the shapes with more unknowns than usable equations: 4 losses in one
group of 7 ($2\binom{7}{4} = 70$ patterns: 2 groups, any 4 of the 7 shards), 3 in one group plus a
global parity ($2\binom{7}{3} \cdot 2 = 140$), 2 in one group plus both global parities
($2\binom{7}{2} = 42$). No coefficients can save those; a code that decodes everything else is
**maximally recoverable**.

The subtle shape is "2 data shards lost in each group". In each group the local parity gives the
XOR of the two lost shards, so one unknown per group is left; call them $x$ and $y$. The two
global parities then give the values of $ux + vy$ and $u^2x + v^2y$, where
$u = \alpha_{a_1} + \alpha_{a_2}$ and $v = \alpha_{b_1} + \alpha_{b_2}$ are the sums of the two
coefficients in each group (squares add up here: $(\alpha + \beta)^2 = \alpha^2 + \beta^2$,
because the middle term appears twice and cancels). Two such equations have one solution iff their
determinant $uv^2 + u^2v = uv(u + v)$ is not 0, that is iff $u \ne v$ ($u$ and $v$ themselves are
never 0, because all coefficients differ). Azure's construction takes group 0's alphas from bytes
using only the low 4 bits and group 1's from the high 4 bits, so those sums never collide;
`lrc_global_rows` does the same (1..6 and 16..96) and reaches 1,568. Other coefficients that pass
the 3-loss test can miss some: of the sequences $\alpha_j = 2^{1+sj}$ with $s = 1, \dots, 254$, 248 pass
that test, and they recover between 1,538 and 1,568 patterns ($s = 7$: 1,567, exercise 4).

**Versus RS(6,3)**, which also repairs with 6 reads: LRC stores 1.33x instead of 1.5x (11% less
disk) for nearly the same durability (13.3 vs 13.6 nines at equal MTTR). Degraded reads also touch
6 shards instead of 12, which roughly halves the chance of meeting a slow shard: if 1% of all
reads are slow, $1 - 0.99^{12}$ = 11.4% of the 12-shard reads wait for one, but only $1 - 0.99^6$
= 5.9% of the 6-shard reads. The tail itself shrinks less (p99 48 → 43 ms with the latencies of
exercise 7).

**The other way to cut repair traffic: regenerating codes.** LRC reads fewer *shards*;
regenerating codes (Dimakis et al., IEEE Transactions on Information Theory, 2010) read *less of
each shard*. Every shard is split into $\ell$ sub-chunks and a replacement downloads a fraction of
each of $d$ helpers. At the minimum-storage point (MSR) the code stays MDS at the same $n/k$
overhead, and each helper sends only $1/(d-k+1)$ of its shard, so rebuilding one shard downloads
$d/(d-k+1)$ shard-sizes instead of $k$: with RS(10,4) parameters and $d = 13$ helpers,
$13/4 = 3.25$ instead of 10 (67.5% less); Ceph's documentation for its Clay plugin with $k = 8$,
$m = 4$, $d = 11$ gives $11 \times 1/4 = 2.75$ shard-sizes instead of 8. **Clay codes** (Vajha et
al., USENIX FAST 2018) are a practical MSR construction; on Ceph the authors measured 2.9x less
repair network traffic than RS for a (20,16) code. Facebook's **Hitchhiker** (Rashmi et al.,
SIGCOMM 2014) "piggybacks" extra functions on RS and cut reconstruction network and disk traffic
by roughly 25–45% (35% measured in an HDFS cluster at Facebook) with the same storage and fault
tolerance. What it costs: each repair contacts $d$ helpers, usually $n - 1$ (LRC contacts 6), so
degraded reads fan out wider; sub-packetization ($\ell = q^{n/q}$ with $q = d - k + 1$: 64
sub-chunks per shard in Ceph's example) turns one sequential read per helper into many small ones
unless the layout is tuned; and the codec is far more complex (current Ceph documentation marks
the Clay plugin deprecated). Rule of thumb: LRC when degraded-read fan-in and simplicity matter,
MSR-style codes when cross-rack repair bandwidth is the bottleneck.

**When not to use LRC.** When you must survive *any* 4 losses (use MDS), with narrow stripes
($k \le 6$, RS repair is already cheap), or when placement cannot keep each local group spread
across failure domains.

## 7. Chunking: fixed-size blocks vs content-defined chunking

**The problem.** A user edits one paragraph of a 1 GB file; a backup snapshots a disk that
changed in a few places. You want to upload and store only what changed, so you cut files into
chunks and recognize chunks you already have (section 8). The question is *where to cut*.

**Fixed-size chunking** (`fixed_chunks`) is fast and perfect for in-place overwrites, but an
*insertion* or *deletion* shifts every later byte, so every later chunk changes. With $e$ random
edits only the bytes before the first edit survive. The edits cut the file into $e + 1$ pieces of
equal average length, so the average reuse is $1/(e + 1)$.

**Content-defined chunking (CDC)** cuts where the content says so: slide a rolling hash and cut
when it matches a pattern (e.g. top 13 bits zero, probability $2^{-13}$ per byte). Waiting for
something that happens with probability $p$ takes $1/p$ tries on average, as a six takes 6 rolls
of a die, so these chunks are ~8 KiB long. The hash depends only on the last few dozen bytes, so
after an edit the cut points re-synchronise within one chunk and every later chunk is unchanged.
LBFS (SOSP 2001) introduced it; backup tools (restic, borg) and sync systems use it. The **Gear
hash** (FastCDC) is one shift and one add per byte:

```cpp
// chunking.hpp, gear_chunks (core loop)
h = (h << 1) + GEAR[static_cast<u8>(data[i])];
++i;
const std::size_t length = i - start;
if ((length >= min_size && (h & mask) == 0) || length >= max_size) {
    chunks.push_back(data.substr(start, length));
    start = i, h = 0;
}
```

The shift makes bit $j$ depend only on the last $j + 1$ bytes (an implicit 64-byte window), so the
mask must test the **top** bits (`top_mask`). `rabin_chunks` uses an explicit 48-byte polynomial
window and costs about 6 times as much here (`./run blob_storage/chunking`: ~3.5 ms vs ~0.6 ms per
MiB; FastCDC ~0.5 ms). Because no cut is allowed before `min_size`, the mean chunk is about
$\text{min} + 2^{\text{bits}}$ (9,638 bytes for Gear with an 8 KiB mask and 2 KiB minimum).

**FastCDC's two tricks** (Xia et al., USENIX ATC 2016): skip hashing the first `min_size` bytes,
and *normalized chunking*: a harder mask (2 more bits) before the target size and an easier one
after, which squeezes sizes around the target.

![Chunk size distribution](images/chunk_sizes.svg)

**What to look at:** Rabin and Gear give the geometric shape of "cut with probability $2^{-11}$
per byte after the minimum": a pile-up above 512 bytes and a long tail (sd 2,183 and 1,839
bytes for a 2 KiB target). FastCDC's sd is 722 bytes, most chunks between 2 and 3.5 KiB.

**Why the spread matters.** An edit lands in a chunk with probability proportional to its size.
Take two chunks of 1 KB and 9 KB: a random byte lies in the big one 9 times out of 10, so the
chunk that an edit invalidates is on average $0.1 \cdot 1 + 0.9 \cdot 9 = 8.2$ KB, not the mean of
5 KB. For any sizes $S$ with mean $\bar{s}$ and standard deviation $\sigma$ this *size-biased*
mean is $E[S^2]/E[S] = \bar{s} + \sigma^2/\bar{s}$, where $E$ is the average over the chunks and
$E[S^2] = \bar{s}^2 + \sigma^2$. On the check's corpus that is about
$4{,}835 + 3{,}634^2/4{,}835 \approx 7{,}600$ bytes for Gear vs
$4{,}463 + 1{,}377^2/4{,}463 \approx 4{,}900$ for FastCDC. Big chunks are where edits land.

![CDC dedup vs edits](images/cdc_dedup_vs_edits.svg)

**What to look at:** after one 16-byte insertion into 512 KiB, fixed 4 KiB blocks keep 49.7% of
the bytes (on the $1/(e+1)$ curve) and CDC keeps 98.5–99.1%; after 8 insertions, 12.2% vs 93.0%
(FastCDC); after 64, 1.2% vs 56.7%, with Gear at 40.6% because of its wider sizes. On a 1 MiB file
`./run blob_storage/chunking` shows the asymmetry: an insertion or deletion in the middle leaves
fixed chunking at 50.0% (65 new chunks) and every CDC at ≥ 98.8% (1 new chunk), but an in-place
*overwrite* costs fixed chunking only 1 chunk too. So block devices and databases use fixed
blocks; file sync and backup use CDC.

**Choosing the chunk size.** Each chunk costs an index entry (~50 bytes with its hash). Per PB:
8 KiB chunks mean $1.2 \times 10^{11}$ entries (~6 TB of index, sharded on SSD: backup
appliances); 64 KiB, ~760 GB; 4 MiB (Dropbox's block size), $2.4 \times 10^8$ entries, ~12 GB,
in RAM but coarse dedup.

**When not to use CDC.** Per-file compressed or encrypted data (an edit rewrites everything
after it), in-place-overwrite workloads, tiny objects. And never mix the absolute offset into
the cut decision: that brings the shift problem back.

## 8. Content addressing and deduplication

**The problem.** The same installer uploaded by a million users, nightly backups 99% identical
to last night's: storing each copy wastes most of the disk.

**Content addressing** names every chunk by the SHA-256 of its bytes (`ChunkStore::put`):

- **Dedup is a lookup.** In the check, 5 identical 60 KB objects write 60,000 bytes, not
  300,000; `./run blob_storage/object_store` stores two 200 KB objects differing by a 4-byte
  insertion in 204,179 unique bytes instead of 400,004 (306,366 physical after RS(4,2)).
- **Integrity is free**: the name is the checksum, re-verified on every read (`get`).
- **Immutability is guaranteed**: chunks can be cached forever, anywhere.

**Collisions?** $n$ chunks make about $n^2/2$ pairs, and each pair collides with probability
$2^{-256}$ (the birthday bound). For $n = 10^{12}$ chunks:

```math
P(\text{collision}) \approx \frac{n^2}{2^{257}} = \frac{10^{24}}{2.3 \times 10^{77}} \approx 4 \times 10^{-54}
```

Hardware faults and your own bugs are vastly more likely. Use a cryptographic hash (SHA-256,
BLAKE3): with weak hashes an attacker can manufacture collisions (SHA-1 collisions have been
public since 2017).

**Dedup scope is a security decision.** Cross-user dedup leaks existence: an instant upload
tells an attacker that *someone* stored that exact file (Harnik, Pinkas and Shulman-Peleg, IEEE
Security & Privacy magazine, 2010). Dedup per tenant or server-side only. Per-user client-side encryption defeats
cross-user dedup; *convergent encryption* (key = hash of content) restores it along with the
leak. Dedup pays for backups, VM images, file versions, container layers and build caches
(OCI images, Bazel's remote cache, Git objects are content-addressed by design), not for photos
and videos (already unique and compressed).

## 9. Reference counting, garbage collection and the dedup race

**The problem.** With shared chunks, deleting an object must not delete chunks others still use,
and a chunk's last reference can vanish just as someone is about to reuse it.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Reference counting | +1 per manifest or in-progress part, −1 on release, free at 0 | incremental, prompt | lost decrement leaks, double decrement corrupts | online path |
| Mark and sweep | walk all metadata, keep what is referenced | obviously correct, self-healing | scans everything | periodic audit |

`object_store.hpp` does both: `incref`/`decref` on every commit, delete and multipart step, and
`referenced_digests()` as the reference. After 300 random operations the check finds every
refcount equal to the mark-and-sweep count, GC freeing exactly the unreferenced chunks (174
freed, 23 kept) and every live object equal to a shadow copy.

**The race.** Dedup creates a window where a chunk is in use but not yet referenced:

```mermaid
sequenceDiagram
    participant B as Upload of object B
    participant S as Chunk store
    participant G as Garbage collector
    participant A as Delete of object A
    B->>S: stage, does chunk X exist?
    S-->>B: yes (dedup hit, nothing uploaded)
    A->>S: delete A, decref X, refcount now 0
    G->>S: sweep finds X with refcount 0, deletes X
    B->>S: commit B with manifest [X]
    S-->>B: X is gone, so B is corrupt or the commit fails
```

The fix is a **grace period**: `stage` and `decref` touch the chunk, and `gc(grace_s)` only
collects chunks unreferenced *and* untouched for longer than any stage-to-commit gap (upload
timeout plus clock skew). `commit` also checks that all its chunks exist before it changes
anything, so the worst case is a retried PUT, never a visible corrupt object. The check replays
this interleaving: with a 600 s grace B survives; with no grace period (`gc(0)`, the negative
control) B's chunk is already gone. Leases on staged chunks or generation-based GC achieve the
same.

**When not to delete promptly.** GC bugs destroy data that every replica and parity agree on.
Mature stores soft-delete, reclaim later after an independent audit, and alarm on GC rate
spikes.

## 10. Multipart and resumable uploads, presigned URLs

**The problem.** A 5 GB video over a 20 Mbit/s uplink takes
$5 \times 10^9 \times 8 / (2 \times 10^7) = 2{,}000$ s, 33 minutes. If the connection drops with
probability 2% per minute, one stream succeeds with probability $0.98^{33} \approx 0.51$. And API
servers should not proxy 5 GB.

**Multipart upload** (`create_multipart_upload`, `upload_part`, `complete_multipart_upload`):
parts go up independently, in parallel, in any order; only failed parts are retried. With 100 MB
parts (40 s each) a part fails with probability $1 - 0.98^{40/60}$ = 1.3% and costs 40 s, not 33
minutes. As in S3:

- Re-uploading a part number replaces it (idempotent retries); completion validates ascending
  part numbers and ETags and concatenates part *manifests*, copying no bytes.
- Every part but the last must meet the minimum size (S3: 5 MiB to 5 GiB, at most 10,000 parts).
- The ETag is `md5(md5(part1) || md5(part2) || ...)-N`, *not* the content MD5, a classic
  client bug.
- Unfinished uploads keep (and in S3 bill) their parts until aborted: add a lifecycle rule.

Resumable uploads (the tus protocol, GCS resumable sessions) are the sequential variant: ask
the server for its committed offset, continue from there.

**Presigned URLs** let clients move bytes straight to storage: your API authorizes, then signs
`(method, bucket, key, expiry)` with a server-side secret, and the storage front end recomputes
the HMAC in constant time.

```cpp
// object_store.hpp, class ObjectStore
std::string sign(const std::string& method, const std::string& bucket, const std::string& key, i64 expires) const {
    return hex(hmac(sha256, options.secret, f("{}\n{}\n{}\n{}", method, bucket, key, expires)));
}
```

The check confirms rejection after expiry, with a changed key, and with another method. AWS's
Signature Version 4 also signs date, region, headers and optionally a payload hash, and caps
presigned URLs at 7 days.

```mermaid
sequenceDiagram
    participant U as Browser
    participant API as Your API
    participant S as Object store
    U->>API: request upload of video.mp4 (5 GB)
    API->>API: authorize, pick key, create multipart upload
    API-->>U: upload id + presigned URL per part (15 min expiry)
    par parts in parallel
        U->>S: PUT part 1 (presigned)
        U->>S: PUT part 2 (presigned)
        U->>S: PUT part 3 (presigned)
    end
    S-->>U: ETag per part
    U->>API: done, with the part ETags
    API->>S: complete multipart upload (ordered parts)
    S-->>API: object ETag ...-3
    API-->>U: 201 Created, enqueue transcoding
```

**When not to.** Small objects (multipart is three round trips instead of one), and anything
needing instant revocation: a presigned URL is a bearer token until it expires, so keep
expiries short and scope each URL to one key and method.

## 11. Consistency, versioning and conditional writes

**The problem.** PUT a new `config.json`, then GET: new bytes or old? LIST right after a PUT:
is the key there? Two writers race: who wins, and can one avoid clobbering the other?

**S3's history.** For most of its life S3 gave read-after-write consistency for new objects but
only eventual consistency for overwrites, deletes and listings, and big-data tools built
workarounds (S3Guard, EMRFS consistent view). In December 2020 it became strongly consistent for
GET, PUT, LIST and DELETE at no extra cost; AWS has described the mechanism as a change on the
metadata path (a replicated component that tells caches when they may be stale), not the data
plane.

**Why objects make it easier.** Bytes are immutable and written before the commit; only the
`key -> version` pointer mutates. Strong consistency is a property of the metadata service
alone: a linearizable conditional write ([`../consensus/`](../consensus/)), which is `commit()` in
the toy.

**Concurrency control.** Plain PUTs are last-writer-wins. `If-None-Match: *` creates only if
absent (`commit` with `if_none_match` throws `PreconditionFailed`): write-once outputs, leader
files. `If-Match: <etag>` is compare-and-swap on one key, the hook table formats like Iceberg and
Delta need (or an external catalog) to commit safely. S3 added conditional writes in 2024.
**Versioning** keeps every version and turns DELETE into a *delete marker*
(`create_bucket(name, true)`), so mistakes are recoverable; expire non-current versions or the
bucket grows forever. *Object lock* (WORM) forbids deletion before a retention date; in compliance
mode not even the account root can shorten it: ransomware-resistant backups.

**Cross-region replication is asynchronous.** Strong consistency holds *within* a region; S3
Replication (like Azure GRS and GCS dual-region) copies new versions to another region in the
background, so a regional disaster loses the writes still in flight (your RPO), and a reader in
the second region can see an older version. S3 Replication Time Control is designed to replicate
99.99% of new objects within 15 minutes (its SLA commits to 99.9%); without it, replication is
usually fast but unbounded (AWS notes some objects can take hours). Deletes are a policy choice (delete markers are not replicated by default), which is
exactly what protects you from a mistaken or malicious bulk delete. The trade-off is the one in
[`../replication/`](../replication/): synchronous geo-replication would add a cross-region RTT
(tens of ms) to every PUT. Write the RPO into the design, and replicate to a bucket in another
account if the threat is a compromised credential, not a lost region.

**When not to coordinate through the object store.** Conditional writes are single-key; for
multi-key invariants use a database or a metadata log and keep only the bytes in objects.

## 12. The small-file problem: Haystack and packing

**The problem.** Facebook's Haystack paper (OSDI 2010) describes over 260 billion images and
20 PB (about 80 KB per image), a billion new photos (~60 TB) a week, and over a million images
per second at peak. With one file per photo on NFS, a read cost several disk I/Os (path to
inode, inode, data) because file-system metadata no longer fit in RAM. A disk does on the order
of 100–200 random I/Os per second: 3 I/Os per read means ~50 photos/s per disk, 1 I/O means
~150, a 3x difference in disks for the same load.

**Haystack's fix: pack small objects into big files and keep the index in memory.** A physical
volume is one large append-only file of "needles" (header with key, flags, size, checksum, then
the data); each machine keeps `photo id -> (volume, offset, size)` in RAM, so a read is one
seek. Deletes set a flag and **compaction** reclaims space (LSM-style, see
[`../storage_engines/`](../storage_engines/)). Logical volumes are replicated on 3 machines; a CDN
and an internal cache absorb popular and fresh photos.

**The general lesson: decouple the object from the unit of storage.** Large stores pack small
objects into big extents and erasure-code the *extent*, not the object, with GC compacting
extents whose live fraction drops. The toy stores each chunk separately for clarity; exercise
5 adds packing. **When not to pack:** large objects are their own extents, and packing makes
deletion two-step, so know how long "deleted" bytes physically survive.

## 13. Tiers, lifecycle and cost

**The problem.** Most stored data is cold (logs, backups, old photos, archives), and paying hot
prices for it is the biggest storage cost mistake. Clouds sell the same durability at very
different prices by trading latency, retrieval fees and minimum durations. Amazon S3 list
prices (us-east-1, first band, from the public pricing page; they change, so treat them as
orders of magnitude), as in `TIERS` of `object_store.hpp`:

| Tier | Storage \$/GB-month | Retrieval \$/GB | Minimum duration | First byte |
|---|---|---|---|---|
| S3 Standard | 0.023 | 0 | none | milliseconds |
| S3 Standard-IA | 0.0125 | 0.01 | 30 days | milliseconds |
| Glacier Instant Retrieval | 0.004 | 0.03 | 90 days | milliseconds |
| Glacier Flexible Retrieval | 0.0036 | 0.01 (standard) | 90 days | minutes to hours |
| Glacier Deep Archive | 0.00099 | 0.02 (standard) | 180 days | within 12 hours |

![Tier costs](images/tier_costs.svg)

**What to look at:** storage alone spans 23x (\$23 to \$0.99 per TB-month). The right panel adds
the retrieval of a fraction $f$ of the data each month. In \$ per TB-month, IA costs 12.5 for
storage plus 10 for each full read, so it costs as much as Standard when $12.5 + 10f = 23$, that
is $f = 1.05$: reading everything a bit more than once a month. In the same way Glacier IR and IA
cross at $f = 0.425$, and Deep Archive and Flexible at $f = 0.26$ (the black dots). So for data
read less than about once a month Standard never wins on storage plus retrieval; what keeps data
there is request fees, small objects (IA bills a minimum size), unpredictable access and
early-deletion penalties, which is what intelligent tiering automates. **Lifecycle rules**
(`apply_lifecycle`) move versions by age, expire old versions and logs, and abort incomplete
uploads; deleting is the cheapest tier.

**At scale.** 1 PB in S3 Standard is about \$21–23k per month. On your own fleet the scheme
multiplies raw disk: 100 PB logical is 300 PB raw with 3x replication, 140 PB with RS(10,4), 133
PB with LRC(12,2,2). At an assumed \$5 per raw TB-month fully loaded, 3x → LRC saves 167,000 TB ×
\$5 ≈ \$835k per month. **Egress** is the hidden line item: internet egress is priced per GB, on
the order of \$0.05–0.09 at list price, more than a month of storage, which is why a CDN fronts
anything popular (section 15). **When not to tier:** bursty restores, tiny objects, data deleted
before the minimum duration.

## 14. Integrity: checksums end to end, scrubbing and bit rot

**The problem.** Storage returns wrong data without an error: latent sector errors, misdirected
writes, firmware, RAM and software bugs. A field study of 1.5 million disks (Bairavasundaram et
al., SIGMETRICS 2007) found latent sector errors on 3.45% of them within 32 months, and on 3.15%
of the large "nearline" disks in their first year. At exabyte scale "rare" means daily: 1 EB is
50,000 disks of 20 TB, and 3% of those per year is about 4 new cases a day.

**Defense in depth, as in `object_store.hpp`:** (1) a *client checksum* verified before commit
(S3: `Content-MD5`, and since 2022 CRC32, CRC32C, SHA-1 or SHA-256); (2) a *per-shard CRC* checked
on every read, where a mismatch makes the shard an **erasure** that the code repairs like a dead
disk (`healthy_shards`); (3) the *end-to-end SHA-256* re-checked after decoding, catching bugs in
the decode path; (4) **scrubbing** everything in the background (`scrub`, `repair`). The check
flips bits in 82 shards (≤ 2 per chunk): reads stay correct, scrub finds exactly those 82, repair
rewrites them, a second scrub finds none. Remove the CRC test (exercise 3) and layer 3 catches the
corruption with an `IoError` instead of returning wrong bytes.

**Scrub rate is a durability knob.** An undetected latent error silently removes a shard of
redundancy. Scrubbing a 20 TB disk at a 20 MB/s background budget takes $10^6$ s, about 12
days; faster scrubs steal bandwidth from users. **Software is the bigger risk:** S3's ShardStore
was validated with reference models and property-based testing (Bornholt et al., SOSP 2021),
the pattern of this folder's check applied to production. **When not to trust a checksum:** CRCs
catch accidents, not attackers (use a MAC or cryptographic hash), and a checksum computed after
the corruption proves nothing, so compute it at the source and carry it end to end.

**Encryption at rest is envelope encryption.** Encrypting petabytes directly under one master
key would put the KMS on every read and make rotation a re-encryption of everything. Instead
each object (or chunk) gets its own random *data key* (AES-256-GCM, whose tag doubles as a
cryptographic integrity check); the data key is encrypted by a *key-encryption key* held in a
KMS/HSM and stored, wrapped, in the object's metadata. A read unwraps the data key (one KMS call,
cached or amortized: S3 Bucket Keys exist to cut those calls and their cost) and decrypts locally.
Rotating the master key re-wraps small data keys, not data; deleting a tenant's key
*crypto-shreds* every copy, replica, parity shard and backup at once (question 25). S3 has
encrypted all new objects by default (SSE-S3) since January 2023; SSE-KMS adds per-key audit
and access policy. Encryption fights dedup: encrypt *after* dedup with per-tenant keys
(section 8), or accept no cross-tenant dedup.

## 15. In front of the blobs: CDN, range requests and video

**The problem.** A popular object read millions of times worldwide costs egress, 100+ ms of RTT
for distant users, and a hot partition.

**A CDN is a cache of immutable objects.** Put the content hash or version in the URL and the
response can be cached with `Cache-Control: public, max-age=31536000, immutable`; updates get new
URLs instead of invalidations. With hit ratio $h$ the origin sees $(1 - h)$ of the traffic: 1
PB/month at 95% is 50 TB at the origin, at 99% only 10 TB ([`../caching/`](../caching/),
[`../networking/`](../networking/)). An origin shield collapses many edges' misses into one.
**Range requests** (`get_object` with a byte range) fetch only overlapping chunks: video seeking,
resumed downloads, Parquet footers and column chunks (the check verifies 30 random ranges).

**Video** ([`../interviews/10-video-streaming.md`](../interviews/10-video-streaming.md)): the
multipart upload lands in a raw bucket; transcoding produces a **bitrate ladder** (several
resolutions and bitrates) cut into **segments** of a few seconds (HLS or DASH) plus a playlist.
Each segment is an immutable, CDN-cacheable object and the player picks a rendition per
segment from measured bandwidth. Renditions multiply storage, so the long tail keeps fewer and
moves to colder tiers. **When not to use a CDN:** private objects read once (backups, logs);
presign straight to the bucket.

## 16. Case studies

### Amazon S3: eleven nines, strong consistency, verified storage nodes

- **Context:** The original cloud object store (2006); more than 100 trillion objects by AWS's
  2021 count.
- **Problem:** Across millions of drives, disks fail every day, so durability must come from
  redundancy and fast repair rather than reliable hardware; and for 14 years
  overwrites and listings were only eventually consistent, so analytics frameworks built
  consistency workarounds.
- **What they did:** A durability design target of 11 nines (section 3), with the standard
  classes spread across multiple availability zones and continuous integrity checking and repair
  (section 14). In December 2020, strong read-after-write consistency for GET/PUT/LIST/DELETE at
  no extra cost: a metadata-path change (section 11; the toy's atomic `commit()`). The storage
  node was rewritten as ShardStore (Rust, LSM-based) and validated with lightweight formal
  methods: executable reference models plus property-based tests, the shape of `blob_check.cpp`.
- **Trade-off / what it cost:** Years of work on the metadata path; a deliberately narrow API.
- **Lesson for your interviews:** "Durability is a model plus operational discipline;
  consistency is a property of the metadata service, because the bytes are immutable."
- **Source:** AWS, Amazon S3 FAQs; AWS News Blog, "Amazon S3 Update: Strong Read-After-Write
  Consistency", 2020; Bornholt et al., SOSP 2021.

### Facebook Haystack and f4: replicate hot photos, erasure-code warm ones

- **Context:** Haystack (2010): 260+ billion images (each photo stored in four sizes), 20+ PB, a
  million images/s at peak. f4 (2014): the warm tier for BLOBs whose request rate had dropped.
- **Problem:** NFS spent its seeks on file-system metadata (section 12); later, keeping every
  BLOB in Haystack's 3x-replicated RAID-6 volumes cost an effective replication factor of 3.6.
- **What they did:** Haystack packed photos into large append-only volumes with an in-memory
  index: one disk I/O per read. f4 stores warm BLOBs as RS(10,4) within a cell and survives a
  datacenter loss by storing the XOR of blocks from two datacenters in a third: effective
  replication 2.8 (RS(10,4) in two places) or 2.1 (XOR scheme) instead of 3.6. Toy versions:
  `ReedSolomon(10, 4)` and `gf256::xor_bytes`.
- **Trade-off / what it cost:** Slower degraded reads and recovery, a migration pipeline between
  tiers, compaction for deletes.
- **Lesson for your interviews:** "Segment by temperature: replicate hot data, erasure-code warm
  and cold data, move data between tiers in the background."
- **Source:** Beaver et al., "Finding a Needle in Haystack", OSDI 2010; Muralidhar et al., "f4:
  Facebook's Warm BLOB Storage System", OSDI 2014.

### Microsoft Azure Storage: Local Reconstruction Codes

- **Context:** Azure Storage writes large append-only extents, seals them, and erasure-codes them
  in the background.
- **Problem:** RS(12,4) is cheap (1.33x) but every single-fragment repair or degraded read
  touches 12 fragments, and single failures are the common case.
- **What they did:** LRC(12,2,2) (section 6): one lost fragment is rebuilt from 6; every 3-loss
  and 86% of 4-loss patterns are recoverable (the check reproduces 560/560 and 1,568/1,820), with
  global coefficients chosen to make the code maximally recoverable.
- **Trade-off / what it cost:** Not MDS; placement must respect the local groups.
- **Lesson for your interviews:** "Optimize the common failure: most repairs are single-fragment."
- **Source:** Huang et al., "Erasure Coding in Windows Azure Storage", USENIX ATC 2012.

### Dropbox Magic Pocket: an in-house, content-addressed block store

- **Context:** Dropbox splits files into blocks of up to 4 MB addressed by SHA-256; clients sync by
  exchanging hashes and uploading only missing blocks (sections 7–8).
- **Problem:** At hundreds of petabytes, public-cloud storage dominated cost.
- **What they did:** Built Magic Pocket and, as announced in 2016, moved the large majority of user
  data off S3. Their blog describes immutable blocks grouped into larger volumes, replication on
  write followed by erasure coding, zones and cross-region replication, and background verifiers.
- **Trade-off / what it cost:** A long-lived hardware and storage engineering investment.
- **Lesson for your interviews:** "Content addressing turns sync into a set difference of hashes;
  build-vs-buy for storage flips at very large scale."
- **Source:** Dropbox Tech Blog, "Scaling to exabytes and beyond" and "Inside the Magic Pocket",
  2016.

### Backblaze: 17+3 Reed-Solomon across Storage Pods, and public drive stats

- **Context:** A backup and object-storage provider on its own dense Storage Pod servers.
- **Problem:** Survive whole-server failures without 3x replication's cost.
- **What they did:** A Vault is 20 pods; each file becomes 17 data + 3 parity shards, one per pod:
  any 3 pods can fail, at 1.18x overhead. They open-sourced their Java Reed-Solomon library and
  publish quarterly drive statistics, the best public source for AFRs (roughly 1–2% per year).
- **Trade-off / what it cost:** Wide stripes: 17 reads per repair (18.9 h vs 1.1 h for
  replication in section 5's model) and 20 independent machines per stripe.
- **Lesson for your interviews:** "Wide codes minimize overhead and pay in repair bandwidth: good
  for cold data."
- **Source:** Backblaze blog, "Backblaze Vaults: Zettabyte-Scale Cloud Storage Architecture"
  (2015); Backblaze Drive Stats.

### Google GFS and Colossus: a single metadata master and its successor

- **Context:** GFS (2003) stored crawl and index data on commodity machines.
- **Problem:** Huge files, append-heavy workloads, constant component failures.
- **What they did:** One master held all metadata in memory; 64 MB chunks were replicated 3x on
  chunkservers; clients asked the master for locations, then streamed from chunkservers: the
  section 2 split in its purest form. The single master became the scaling wall (file counts,
  metadata QPS). Google's 2021 post says its successor Colossus spreads metadata over many
  "curator" servers that store it in Bigtable, which let it scale over 100x past the largest GFS
  clusters; Google talks have also described Reed-Solomon encoding replacing 3x replication.
- **Trade-off / what it cost:** Relaxed consistency pushed work to applications.
- **Lesson for your interviews:** "Keep metadata off the data path, and expect metadata to become
  the bottleneck before bytes do."
- **Source:** Ghemawat, Gobioff, Leung, "The Google File System", SOSP 2003; Google Cloud blog, "A
  peek behind Colossus, Google's file system", 2021.

### Outage: Amazon S3 us-east-1, 28 February 2017

- **Context:** S3's largest region, with much of AWS and the web depending on it.
- **Problem:** Debugging a slow billing subsystem, an engineer ran a playbook command to remove a
  few servers; one input was wrong and far more were removed, including capacity of the
  **index** subsystem (metadata and locations of every object in the region) and the
  **placement** subsystem (which depends on the index). Both needed full restarts, untested at
  that scale for years; requests failed for several hours and dependent services, including for
  a while the status dashboard, were impaired.
- **What they did:** Made the tool remove capacity slowly and refuse to go below any subsystem's
  minimum, audited other tools, and accelerated partitioning the index into smaller cells.
- **Trade-off / what it cost:** No data lost, availability lost: the metadata plane of section 2
  was the region's single point of failure.
- **Lesson for your interviews:** "Protect the metadata plane: cells, rate-limited destructive
  tooling, rehearsed cold restarts."
- **Source:** AWS, "Summary of the Amazon S3 Service Disruption in the Northern Virginia
  (US-EAST-1) Region", 2017, [aws.amazon.com/message/41926](https://aws.amazon.com/message/41926/).
- **Full analysis:** [`case_studies/postmortems.md`, incident 7](../case_studies/postmortems.md#7-aws-s3-a-mistyped-command-forced-a-cold-restart-2017-02-28): timeline, contributing factors and every fix.

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Redundancy scheme | "Use 3 replicas" or "use erasure coding" | picks RS/LRC per tier with overhead and repair math | sets a temperature-based policy (replicate on write, EC when warm, tier when cold) and owns the migration machinery between them |
| Durability | quotes "11 nines" | derives nines from AFR, MTTR and the code; knows per-stripe vs per-fleet | treats correlated failures, placement, deletes and software bugs as the real risk; budgets for scrubbing, audits and restore drills |
| Cost | storage \$/GB | adds requests, retrieval, egress and minimum durations | models 3-year TCO: raw disk × overhead, repair network, power, egress; knows where build-vs-buy flips |
| Operability | "replicas fix failures" | designs repair, scrub and GC rates and their bandwidth budgets | designs for blast radius: cells, rate-limited destructive tools, reversible deletes, metadata cold-start drills |
| Data lifecycle | adds a TTL | lifecycle tiers, versioning, abort-incomplete-uploads rules | privacy/legal deletion SLAs through dedup, packing, backups and replicas; retention vs deletion conflicts |

Principal-level judgement:

- **The question behind the question.** "Design blob storage" usually means "show me you can
  separate metadata from data, and reason quantitatively about durability vs cost". Lead with
  the split (section 2) and one durability calculation; do not start with disks.
- **Overhead compounds, and sticks.** 3x → 1.33x is 2.25x less raw disk, power and racks
  (~167 PB at 100 PB logical). Changing the code later means re-encoding exabytes: pick one you
  can live with for a decade.
- **Repair bandwidth is the hidden tax.** EC moves cost from disk to network: size the fabric
  for repair storms, rate-limit repair against user traffic, repair the most-damaged stripes
  first.
- **Deletes are the most dangerous operation.** Durability incidents rarely come from coding
  theory; they come from GC bugs, wrong refcounts, bad lifecycle rules and mistyped commands.
  Soft-delete, delayed reclaim, mark-and-sweep audits and canaried GC are cheap insurance.
- **How it ages.** Year 1: one region, replication. Year 2: EC for cold data, lifecycle tiers.
  Year 3: the metadata service is the bottleneck (listing, hot prefixes, cell restarts), dedup
  indexes outgrow RAM, and legal deletion requirements meet dedup and packing. Plan the
  metadata sharding and the deletion story early.
- **Org implications.** The storage team owns everyone's durability: it needs veto power over
  destructive tooling and an on-call for data integrity.

## 18. Practical tips, debugging and common interview mistakes

- **Know the latency regime.** Object-store first-byte latency is tens to hundreds of
  milliseconds; small objects are request-bound (per-prefix rates, per-request fees), large
  ones bandwidth-bound (parallel range GETs, multipart).
- **p99 doubled after a disk failure?** Degraded reads: requests for shards on the dead node now
  decode from $k$ others. Check the repair queue, prioritize hot stripes, consider LRC.
- **Storage bill growing faster than data?** Usual suspects: versioning without
  non-current-version expiry, incomplete multipart uploads never aborted, small objects in IA
  (minimum billable size), and cross-region egress.
- **Hot prefix throttling (HTTP 503 "Slow Down").** All keys share one prefix (`2024-06-01/...`):
  spread the key space or rely on automatic partition splitting with ramp-up time.
- **ETag mismatch on large files.** Multipart ETags are not content MD5s (section 10); use the
  additional checksums instead.
- **Interview mistakes:** using a relational database to store blobs; ignoring metadata
  (listing, versioning, ACLs); "just use 3 replicas" without overhead or durability math;
  erasure-coding small or hot objects; forgetting repair traffic, scrubbing and GC; proxying
  uploads through API servers instead of presigned URLs; quoting 11 nines without saying what
  model and what failures it assumes.

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What distinguishes block, file and object storage, and why does object storage scale more
   easily?
   <details><summary>Answer</summary>

   Block: fixed blocks of a virtual disk. File: POSIX (partial writes, rename, locks) over a
   shared mutable tree. Object: whole immutable objects under flat keys via PUT/GET/DELETE/LIST.
   Immutability makes caching, replication and erasure coding trivial, the flat namespace
   partitions like a key-value store, and only the key-to-version pointer needs strong
   consistency.

   **Follow-up:** A data lake needs atomic commits across thousands of files. How, on immutable
   objects? — Put a small metadata log on top (Iceberg, Delta): a commit writes new immutable data
   files, then atomically swaps one pointer with a conditional write or a catalog transaction, so
   readers see snapshot N or N+1, never a mix. The object store only needs single-key
   compare-and-swap.

   </details>

2. [Senior] Why do object stores separate metadata from data?
   <details><summary>Answer</summary>

   Metadata is small, hot and needs strong consistency (who won an overwrite, what LIST
   returns); data is huge, immutable and needs durability. Each scales on its own curve: a
   sharded, consensus-replicated KV for metadata, dumb storage nodes plus erasure coding for
   data. PUT = stage the bytes, then commit the pointer.

   **Follow-up:** At 100 trillion objects the metadata tier is the bottleneck. How do you shard it
   without breaking LIST? — Range-partition by (bucket, key) so a listing is a range scan over a few
   partitions, split hot ranges automatically and keep each partition consensus-replicated. Hash
   partitioning would spread load more evenly but turn every LIST into a scatter-gather over all
   shards; the price of ranges is hot prefixes that need splitting and ramp-up.

   </details>

3. [Senior] What does "11 nines of durability" mean, and how is it different from availability?
   <details><summary>Answer</summary>

   The annual probability of losing a given object is about $10^{-11}$: with $10^7$ objects,
   expect one loss every $10^4$ years. It is a model-based design target. Availability is
   whether you can read it now; S3's 2017 outage lost availability for hours and no data.

   **Follow-up:** S3 is designed for 11 nines. How could you still lose data? — The model covers
   independent disk failures; real losses come from correlated events, software bugs, your own
   deletes or an attacker's, and region-level disasters. Versioning, object lock, replication to
   another account and tested restores cover what the model can't.

   </details>

4. [Staff] Derive the MTTDL of 2-way replication with failure rate λ per disk and repair rate μ.
   <details><summary>Answer</summary>

   $T_0 = 1/(2\lambda) + T_1$ and $T_1 = 1/(\lambda+\mu) + \frac{\mu}{\lambda+\mu} T_0$ give
   $T_0 = (3\lambda + \mu)/(2\lambda^2) \approx \mu/(2\lambda^2)$. The check verifies the
   general Markov solver against it to $10^{-9}$.

   **Follow-up:** Now 3 replicas. What does the closed form keep and what does it drop? — Climbing
   straight up gives MTTDL $\approx \mu^2/(3\lambda^3)$; it keeps only the most likely path to loss
   and drops the terms smaller by factors of order $n\lambda/\mu$, which is why it lands
   within 0.05% of the exact Markov solution.

   </details>

5. [Staff] How does durability scale with MTTR and with the number of tolerated failures f?
   <details><summary>Answer</summary>

   MTTDL $\approx f! \mu^f (n-f-1)! / (n! \lambda^{f+1})$: loss probability scales as
   $\text{MTTR}^f$, and one more parity shard multiplies MTTDL by about
   $\frac{f+1}{n+1} \cdot \frac{\mu}{\lambda}$. At AFR 2% and MTTR 6 h, $\mu/\lambda$ is ~72,000, so
   RS(10,3) → RS(10,4) gains 4/14 of that, ~20,700 (4.3 nines). For 3x replication, MTTR 1 h vs 4 h
   is a 16x MTTDL difference.

   **Follow-up:** Repairs are parallel in your model. What if a shared network budget makes them
   serial? — With repair rate $\mu$ instead of $i\mu$ in state $i$, the $f!$ in the closed form
   disappears: MTTDL drops 2x for 3x replication and 24x for RS(10,4). After a rack loss MTTR itself
   grows with the number of failed disks, so size the fabric for the worst correlated failure and
   repair the most-damaged stripes first.

   </details>

6. [Senior] Why not do Reed-Solomon arithmetic modulo 256? What is used instead?
   <details><summary>Answer</summary>

   Mod 256 has zero divisors ($2 \times 128 = 0$), so 2 has no inverse and systems can be
   unsolvable. GF($2^8$) treats bytes as polynomials over GF(2): add = XOR, multiply modulo an
   irreducible polynomial (0x11d). Because 0x11d is primitive, log/exp tables make multiply and
   divide three lookups (two logs, one exp) and an addition.

   **Follow-up:** Why GF($2^8$) and not GF($2^{16}$) or a prime field? — One element per byte means
   no packing, and the tables fit in cache (512-byte exp, 256-byte log, 64 KB for full multiply
   tables); SIMD shuffles do 16 or 32 lookups per instruction with split 4-bit tables. GF($2^{16}$)
   allows up to 65,536 shards per stripe at the cost of bigger tables; prime fields need non-byte
   arithmetic and padding.

   </details>

7. [Senior] How does systematic RS(k, m) encode and decode?
   <details><summary>Answer</summary>

   Shards $= G \cdot$ data with $G = [I; P]$ ($n \times k$) such that every $k \times k$
   submatrix is invertible (MDS), e.g. $P$ Cauchy, or $G = V V_{top}^{-1}$. Decode: take any $k$
   survivors, invert their rows of $G$, multiply. Any $m$ losses survive; $m+1$ never do.

   **Follow-up:** A degraded read needs one missing data shard. What is the least work? — Fetch any
   $k$ shards (usually the $k-1$ surviving data shards plus one parity) and compute only the missing
   shard's row of the inverse: one dot product of $k$ shards. To cut the tail, request $k + 1$ and
   use the first $k$ that arrive.

   </details>

8. [Staff] Why is "identity on top of raw Vandermonde rows" a bug?
   <details><summary>Answer</summary>

   Mixing identity rows with Vandermonde rows gives minors of the Vandermonde matrix over non-
   consecutive columns, which can be singular over a finite field. Our naive RS(10,4) has 15 of
   1,001 unrecoverable 4-loss patterns. Use $V V_{top}^{-1}$ or Cauchy.

   **Follow-up:** How would you prove a generator matrix is MDS for RS(20,4)? — Enumerate:
   $\binom{24}{20} = 10{,}626$ submatrices, each a 20x20 rank test, is cheap. For much wider codes
   enumeration explodes, so rely on a construction with a proof (Cauchy, $V V_{top}^{-1}$) plus a
   randomized test of many loss patterns.

   </details>

9. [Staff] Compare 3x replication and RS(10,4).
   <details><summary>Answer</summary>

   3x: 3.0x storage, tolerates 2, repair reads 1x, any replica serves reads. RS(10,4): 1.4x,
   tolerates 4 (17.1 vs 10.9 nines at equal MTTR), repair reads 10x (200 TB to rebuild a 20 TB
   disk), degraded reads decode on the critical path, writes touch 14 nodes. Replicate hot and
   small data, code warm and large data.

   **Follow-up:** When does a blob move from replicated to coded, and what does the move cost? —
   When its extent is sealed and its reads cool (for example no reads for 30 days), decided per
   extent, not per object. The job reads the data once, writes 1.4x as data plus parity shards, then
   deletes the three replicas; schedule it off-peak and rate-limit it like repair.

   </details>

10. [Staff] What do Local Reconstruction Codes buy and what do they give up?
    <details><summary>Answer</summary>

    LRC(12,2,2) adds XOR parities over two groups of 6, so a lost data or local-parity shard is
    rebuilt from 6 reads instead of 12, at RS(12,4)'s 1.33x overhead. It is not MDS: every
    3-loss but only 86% of 4-loss patterns are recoverable (the maximum possible for this
    layout).

    **Follow-up:** Can you get cheap single-shard repair and stay MDS? — Yes, with regenerating
    (MSR) codes such as Clay: repair downloads $d/(d-k+1)$ shard-sizes (3.25 instead of 10 for
    RS(10,4) with $d = 13$) at the same overhead, but contacts $d$ helpers and splits shards into
    many sub-chunks. LRC cuts the number of helpers, MSR cuts the bytes per helper: pick by whether
    fan-in or bandwidth hurts.

    </details>

11. [Staff] Why is repair traffic, not CPU, the real cost of erasure coding?
    <details><summary>Answer</summary>

    SIMD GF(256) runs at GB/s per core, but each rebuilt byte needs $k$ bytes read over the
    network: rebuilding a 20 TB disk under RS(17,3) reads 340 TB and competes with user traffic.
    Slow repairs also widen the vulnerability window.

    **Follow-up:** A rack with 40 disks dies. How do you schedule the repair? — Repair stripes in
    order of remaining redundancy (those that lost two shards first), rate-limit against user
    traffic, spread rebuild targets so no node becomes a hotspot, and wait a short measured timeout
    first: if the rack's power is back in minutes, a full rebuild was wasted traffic.

    </details>

12. [Senior] Why does fixed-size chunking deduplicate badly after an insertion, and how does CDC fix it?
    <details><summary>Answer</summary>

    An insertion shifts all later bytes, so all later blocks change: expected reuse after $e$
    random edits is $1/(e+1)$ (49.7% measured for one edit). CDC cuts where a rolling hash of
    the last ~64 bytes matches a pattern, so boundaries move with the content and resynchronise
    within one chunk (98.5–99.1% reuse).

    **Follow-up:** A user appends 10 bytes to a 2 GB log file every second. What does the CDC sync
    client send? — Only the last chunk changes, so each sync uploads about one chunk, but the
    manifest of ~262,000 digests (8 KiB chunks, 32 bytes each: ~8 MB) dominates. Use a hierarchical
    (Merkle) manifest so only the changed path of hashes travels.

    </details>

13. [Senior] How does FastCDC improve on basic Gear CDC?
    <details><summary>Answer</summary>

    It skips hashing the first min-size bytes (speed) and normalizes chunk sizes with a harder
    mask before the target and an easier one after (sd 722 vs 1,839 bytes at a 2 KiB target). An
    edit invalidates a size-biased chunk, $\bar{s} + \sigma^2/\bar{s}$ bytes on average, so
    narrower sizes dedup better.

    **Follow-up:** Why not simply use 1 KiB chunks for finer dedup? — Index and manifest size grow
    as 1/chunk size (8 KiB already needs ~6 TB of index per PB), per-chunk request and metadata
    overheads dominate, and compression works worse on tiny chunks. Pick by data type: MiB-scale for
    file sync, ~8 KiB for backup appliances.

    </details>

14. [Staff] Estimate the dedup index for 1 PB at 8 KiB chunks. How do you cope?
    <details><summary>Answer</summary>

    $1.2 \times 10^{11}$ chunks × ~50 B ≈ 6 TB. Shard by hash prefix, keep it on SSD with a
    Bloom filter in RAM for misses ([`../probabilistic/`](../probabilistic/)), use bigger chunks
    for big files, or dedup per tenant.

    **Follow-up:** The index no longer fits in RAM and every lookup costs a disk seek. Fix? —
    Exploit locality: a backup stream repeats last night's chunk order, so on a hit load the whole
    container of neighbouring digests into a cache, and answer most misses from a Bloom filter in
    RAM (Data Domain's design, Zhu, Li and Patterson, FAST 2008).

    </details>

15. [Principal] What are the risks of cross-user deduplication?
    <details><summary>Answer</summary>

    A side channel (an instant upload reveals someone already stored the file), incompatibility
    with per-user encryption (convergent encryption restores dedup and the leak), and harder
    deletion (a chunk is gone only when its last reference is). Dedup per tenant or server-side
    only.

    **Follow-up:** Product wants instant cross-user uploads for a consumer app. Your answer? — Offer
    it only for content that is public by nature (a known installer), or dedup server-side
    asynchronously after the full upload, so timing reveals nothing; the client always sends the
    bytes. You keep the disk savings and give up the bandwidth savings, which is the right trade for
    private data.

    </details>

16. [Staff] Describe the race between dedup and garbage collection, and its fixes.
    <details><summary>Answer</summary>

    Upload B finds chunk X and skips it; A, X's last owner, is deleted; GC frees X; B commits a
    manifest pointing at nothing. Fix with a grace period (stage touches chunks, GC only
    collects chunks untouched longer than any upload), leases or generations, and re-verify
    chunk existence at commit.

    **Follow-up:** Refcounts drifted after a bug. How do you find and repair it safely? — Run
    mark-and-sweep over a consistent metadata snapshot as an audit: over-counts (leaks) are
    reclaimed after the grace period; under-counts are corrected upward immediately and paged on,
    because they precede data loss. The audit itself never deletes without a second, independent
    confirmation.

    </details>

17. [Senior] Why multipart upload, and what does completion do?
    <details><summary>Answer</summary>

    Parallel parts, retry only failed parts, unknown total size. Completion checks ordered part
    numbers and ETags and concatenates part manifests without copying bytes; the ETag becomes
    MD5 of the part MD5s plus "-N". Abort or expire unfinished uploads: their parts are billed.

    **Follow-up:** The client times out on CompleteMultipartUpload and retries. What can it see? —
    Complete commits a manifest, so the first call may have succeeded: the retry can get an error
    that the upload ID no longer exists. Treat that as 'maybe done', check the object's ETag or
    checksum, and only then re-upload.

    </details>

18. [Senior] How do presigned URLs work, and what are the risks?
    <details><summary>Answer</summary>

    The server HMACs (method, bucket, key, expiry, and more in SigV4); the storage front end
    recomputes and checks expiry, so clients move bytes directly and API servers never proxy
    them. They are bearer tokens until expiry: keep them short-lived and scoped to one key and
    method.

    **Follow-up:** Uploads go straight to storage. How do you stop a 50 GB file or a forbidden type?
    — Sign the constraints: a presigned POST policy can bound content-length and content-type, and a
    presigned PUT can sign the length and checksum headers. Then land uploads in a quarantine
    bucket, scan and validate asynchronously, and promote only what passes.

    </details>

19. [Staff] Why was strong consistency easier for S3 than for a general database?
    <details><summary>Answer</summary>

    Bytes are immutable and written before the commit; only the key-to-version pointer mutates.
    Strong consistency reduces to linearizable reads and conditional writes of one metadata
    record, plus caches that respect it, not multi-key transactions.

    **Follow-up:** Strong in-region, async across regions: what does a reader in the replica region
    see? — Possibly an older version until replication lands (minutes, unbounded without a
    replication SLA). Route a writer's reads to the home region for a while (sticky), or have
    clients send the version ID or ETag they expect and fall back to the home region on a mismatch.

    </details>

20. [Senior] What is the small-file problem and how did Haystack solve it?
    <details><summary>Answer</summary>

    One file per object costs several disk I/Os per read for file-system metadata that no longer
    fits in RAM. Haystack packs objects into ~100 GB append-only volumes with an in-memory index
    (id → volume, offset, size): one I/O per read; deletes are flags reclaimed by compaction.

    **Follow-up:** At 10x photos Haystack's in-memory index no longer fits. Now what? — Keep the
    index on SSD with a RAM cache of hot keys: a read becomes one SSD lookup plus one disk seek,
    still far below NFS's several I/Os. Or add machines so each one's volumes, and so its index,
    stay RAM-sized.

    </details>

21. [Staff] Which S3 tier for data of which 10% is read each month?
    <details><summary>Answer</summary>

    Per TB-month: Standard \$23, IA \$13.50, Glacier Instant Retrieval \$7.00, Flexible
    Retrieval \$4.60 (minutes to hours), Deep Archive \$2.99 (up to 12 h). Deep Archive is the
    cheapest if a 12-hour restore is acceptable (it stays cheapest until about 26% is read per
    month); Glacier IR if reads need milliseconds. Mind minimum durations (180 days for Deep
    Archive), per-request restore fees on millions of small objects, and restore bursts.

    **Follow-up:** You need 50 million small objects back from Deep Archive during an incident. —
    Restores are per-object requests billed per request and per GB, take hours, and come back as
    temporary copies: 50 million requests is the bottleneck and the bill. Pack small objects into
    large archives before archiving, keep the latest backup in a warmer tier, and rehearse restore
    throughput.

    </details>

22. [Staff] A node died and p99 GET latency rose for 20 minutes. Explain and fix.
    <details><summary>Answer</summary>

    Degraded reads: shards on the dead node are rebuilt on the fly from $k$ others, so latency
    is the max of $k$ fetches plus decode. Fix with faster repair of hot stripes, LRC (6
    fetches, not 12), hedged reads of $k+1$ shards, and replicated caching of hot objects.

    **Follow-up:** Hedged reads add load. How do you bound it? — Hedge only after the p95 latency
    has elapsed (about 5% extra reads), cap hedges with a token bucket, cancel the loser, and for
    coded data ask for $k + 1$ shards rather than duplicating all $k$ (Dean and Barroso, 'The Tail
    at Scale', 2013).

    </details>

23. [Staff] Why can random placement lose data almost surely when 1% of nodes fail at once?
    <details><summary>Answer</summary>

    One random stripe has all 3 nodes among the 10 dead ones of 1,000 with probability
    $7.2 \times 10^{-7}$ (section 3). That is rare, but there are 10 million stripes: 7.2 are lost on
    average, and P(at least one) = 0.9993. Copysets (333 fixed groups) give 0.00024, at the cost of
    slower recovery; real systems tune scatter width and failure domains.

    **Follow-up:** Copysets lower the loss probability. Why not scatter width 2 everywhere? — Each
    loss event then loses more (a whole copyset's data at once), and only 2 partners can rebuild a
    dead node, so MTTR and exposure grow. A middle scatter width balances how often you lose data
    against how much; some businesses prefer rare large losses to frequent small ones, others the
    reverse.

    </details>

24. [Principal] You run 100 PB on 3x replication. Make the case for erasure coding.
    <details><summary>Answer</summary>

    Raw capacity drops from 300 PB to ~133–140 PB: ~160 PB of disks, racks and power. Costs:
    repair bandwidth, degraded-read latency, a re-encoding pipeline, small-object packing. Roll
    out by age and size (old, large data first), verify with scrubs and shadow reads, migrate in
    rate-limited waves with rollback.

    **Follow-up:** Finance asks for a 3-year TCO including the migration itself. — Savings: about
    160 PB of raw disk; at an assumed \$5 per raw TB-month that is 160,000 TB x \$5 = \$800k a
    month, ~\$29M over 3 years. Costs: re-encoding reads 100 PB once (at a 200 GB/s throttled
    budget, ~6 days of pure throughput, realistically weeks), more repair network, packing and
    on-call. Savings start as replicas are dropped, so migrate the oldest, largest data first.

    </details>

25. [Principal] Design deletion with a 30-day legal deadline in a deduplicated, packed, erasure-
    coded store.
    <details><summary>Answer</summary>

    Per-tenant references and a deletion log; unreferenced chunks pass a grace window, then
    extents holding them are compacted with priority; replicas, parity and backups must expire
    or be rewritten within the deadline. Or crypto-shred: per-tenant or per-object keys, delete
    the key. Prove it with mark-and-sweep audits.

    **Follow-up:** Legal adds: 'and prove it to a regulator'. What evidence do you produce? — A
    deletion log per request with timestamps; audit runs showing no manifest references the tenant's
    chunks; compaction records for the extents that held them; backup expiry dates inside the
    window; and, if you crypto-shred, the KMS/HSM audit record of key destruction.

    </details>

26. [Staff] You must survive the loss of one of three availability zones with erasure coding.
    Which codes work, and what does it cost compared with 3x replication?
    <details><summary>Answer</summary>

    Spread evenly, an AZ holds $\lceil n/3 \rceil$ shards, so you need $m \ge \lceil n/3 \rceil$,
    i.e. an overhead of at least 1.5x: RS(6,3) or RS(10,5) work, RS(10,4) does not (5 shards in
    some AZ).
    The costs (section 3): zero margin during the outage (RS(6,3) is down to exactly $k$ shards);
    repair reads 4 of its 6 helpers across AZs (a 20 TB disk = 80 TB cross-AZ, ~\$1,600 at
    \$0.02/GB); 67% of every healthy GET's bytes come from other AZs; range reads that hit the dead
    AZ decode from 6 shards, 2.67x on average. 3x replication pays 2x the disk instead, but reads
    and repairs locally and still has a spare replica during an AZ outage.

    **Follow-up:** Product wants "an AZ outage plus one disk failure" at the lowest overhead with
    three AZs. Pick the code and compute it. — You need $m \ge \lceil (k+m)/3 \rceil + 1$, that is
    $\lceil (k+m)/3 \rceil \le m - 1$. Because $m - 1$ is a whole number, that means
    $(k+m)/3 \le m - 1$, so $k \le 2m - 3$: RS(3,3) at 2.0x, RS(5,4) at 1.8x, RS(7,5) at 1.71x, RS(9,6) at 1.67x.
    Overhead approaches 1.5x only as stripes widen (more helpers per repair, more shards per
    read), so many designs keep RS(6,3) and accept zero margin for the outage's duration, use a
    fourth AZ (RS(8,4) over 4 AZs survives an AZ plus a disk at 1.5x, +1 in the brute-force
    check), or replicate the hottest data.

    </details>

## 20. Exercises

1. **Break the field.** In `gf256.hpp`, change `POLY = 0x11D` to `0x11B` (the AES polynomial:
   irreducible but 2 is not a generator). Predict which checks fail, run
   `./run blob_storage/blob_check`, and
   explain why irreducible is enough for the field but primitive is needed for the log tables.

   <details><summary>Observed</summary>

   All four section-1 lines fail: "log/exp table multiply == shift-and-XOR multiply" (62,220
   of 65,536 pairs disagree), "every non-zero byte has an inverse ... 2 generates all 255" (2
   has only 51 distinct powers), "a*(b+c) == a*b + a*c ..." (52,020 failures: the tables no
   longer describe a field) and "M * inv(M) == I" (0 of the random matrices invert correctly).
   Section 2 then stops with a `DecodeError` that nothing catches (the first RS(4,2) decode finds
   "survivors have rank < 4"), so nothing after it runs.

   </details>

2. **Break the GC.** In `ChunkStore::gc`, drop `&& info.last_touch <= cutoff`. Predict which check
   fails, and whether the full random-workload GC check also fails.

   <details><summary>Observed</summary>

   "GC with a grace period is safe against the dedup race" fails. The random-workload GC check still
   passes, because no upload is in flight at sweep time: a test that never interleaves can't see a
   race.

   </details>

3. **Break integrity and repair.** (a) In `ChunkStore::healthy_shards`, drop the CRC comparison.
   (b) In `mttdl` (`durability.hpp`), make repairs serial (`b = i > 0 ? mu : 0.0`). Predict what each
   breaks, then decide which repair assumption is more realistic for your fleet.

   <details><summary>Observed</summary>

   (a) Every check up to the bit-rot check passes; that check stops with an `IoError` ("failed
   end-to-end verification") from `ChunkStore::get`: rotten shards are no longer erasures, decode
   uses them, and the SHA-256 (layer 3) catches what the CRC (layer 2) no longer does. (b) Four
   lines fail: "closed-form ... within 1% of exact" (relative error 23) and the three
   "Monte-Carlo MTTDL == Markov" lines (3x replication, RS(4,2), LRC-like; $z$ = +24.4, +19.4,
   +26.1): the simulation still repairs in parallel, the chain no longer does. The 2-replica
   closed form still matches, because with one lost shard serial and parallel repair are the
   same.

   </details>

4. **LRC negative control.** Add a check that LRC global coefficients from an arbitrary sequence
   (e.g. `EXP[(1 + 7 * j) % 255]`) pass the 3-loss test but recover only 1,567 of 1,820 4-loss
   patterns, while the Azure-style coefficients reach the maximum 1,568. Print the singular
   pattern.
5. **Pack small objects.** Add a Haystack-style `Volume` (append-only bytes, in-memory index,
   delete flags, `compact()`) for chunks under 4 KB, erasure-coding whole volumes. Measure
   shards per object; check that compaction keeps every live object and reclaims exactly the
   deleted bytes. Reference: today a 1 KB object is its own RS(4,2) chunk, 6 shards and 6 index
   entries; in a 1 MiB volume of 1 KB objects it is 6 shards per ~1,000 objects (0.006 per
   object). Success: those numbers within 10%, byte-equal reads of every live object after
   compaction, reclaimed bytes == the sum of deleted object sizes.
6. **Copyset placement.** Add a copyset mode to `ChunkStore::place` (198 nodes cut into 33
   fixed groups of 6, each RS(4,2) chunk on one group), kill 3 random nodes at once (1.5%), and
   measure P(some chunk loses 3 of its 6 shards) over many trials with 2,000 chunks. Reference
   (the formula, $\binom{6}{3}/\binom{198}{3} = 20/1{,}274{,}196$ per chunk): random placement
   $1 - (1 - 1.57 \times 10^{-5})^{2000} \approx 0.031$, 3.1%; copysets
   $33 \times 20 / 1{,}274{,}196 \approx 0.0005$, 0.05%. Success: both measured within 3 standard errors; then count the distinct
   helper nodes that rebuild one dead node (~197 random vs 5 copyset) and state the repair-time
   ratio this implies.
7. **Degraded-read latency.** Give each node a lognormal latency, simulate GETs while one node is
   down, and plot p50/p99 for 3x replication, RS(12,4) and LRC(12,2,2). Add hedging (request
   $k+1$ shards, use the first $k$) and measure the p99 gain. Reference (lognormal per-shard
   latency, median 10 ms, $\sigma = 0.5$; 50,000 seeded GETs): one read p50/p99 = 10/32 ms; the
   slowest of 12 = 22/48 ms (with $F(x)$ the share of single reads faster than $x$, all 12 are faster
   with probability $F(x)^{12}$; setting that to 0.99 gives $F(x) = 0.99^{1/12} = 0.9992$, 48 ms);
   12 of 13 hedged =
   18/31 ms; slowest of 6 (an LRC local repair) = 18/43 ms. Success: your p99s within 5% of
   these, and hedging cutting RS(12,4)'s p99 by at least 30%.
8. **Delta sync client.** Write a small sync program: send FastCDC digests, upload only the ones the server
   lacks, commit a manifest. Measure bytes uploaded for 20 random edits to a 10 MB file, fixed vs
   CDC; check that the server's object equals the client's file. Reference (20 insertions,
   8 KiB average chunks, one sync after each): CDC re-uploads ~2 chunks per edit, ≤ ~330 KB in
   total (~3% of one file); fixed 8 KiB blocks re-upload everything after each insertion,
   ~5 MB per edit on average (~100 MB total). Success: CDC below 5% of the file in total, fixed
   ~50% per edit on average, and the server copy byte-equal after every round.
9. **Resumable upload.** Implement a tus-style protocol (`create`, `HEAD` returns the committed
   offset, `PATCH` appends at an offset) over `ObjectStore`, inject random disconnects, and check
   that the final object always equals the source. Success: 200 seeded disconnect schedules all
   end byte-equal; bytes re-sent ≤ one in-flight `PATCH` per disconnect; a `PATCH` at a stale
   offset is rejected (409) rather than appended twice.
10. **Design: photo storage for a billion users.** One-page design doc (use the templates in
    [`../principal/`](../principal/)): upload path with presigned multipart, metadata schema,
    hot/warm/cold tiers with replication → LRC → archive, CDN, deletion SLA, durability and cost
    estimates with the formulas from sections 3 and 13. Compare with
    [`../interviews/27-instagram.md`](../interviews/27-instagram.md).

    Success criteria:
    - Raw storage per tier with the arithmetic (logical PB x overhead) and the monthly bill in \$.
      Reference (assumptions: 100M uploads/day x ~2.5 MB with resized copies = 250 TB/day): hot
      30 days ≈ 7.5 PB logical x 3 = 22.5 PB raw; warm for a year ≈ 90 PB x 1.33 (LRC) = 120 PB
      raw; at the S3 Standard list price of section 13 (\$23/TB-month) the logical 97.5 PB would
      be ~\$2.2M/month, the number an in-house store is measured against.
    - A durability number per tier derived from AFR, MTTR and the code (section 3), plus the
      correlated failure you are most worried about and its mitigation.
    - The upload path never proxies bytes through API servers (presigned multipart) and names its
      retry and abort policy.
    - A deletion SLA that survives dedup, packing, replicas and backups, with its mechanism.
    - The trade-off you accepted (repair traffic, degraded-read latency or tier-transition cost) and
      a rollback plan for the replication → LRC transition.
11. **Design: multi-tenant backup service.** Per-tenant dedup with CDC, retention policies,
    immutable (object-lock) backups against ransomware, restore SLOs, and crypto-shredding for
    tenant deletion. Estimate the dedup index size and the monthly bill for 10 PB logical.

    Success criteria:
    - Dedup index size from chunk size and entry size, with the arithmetic. Reference: at a 5:1
      dedup ratio 10 PB logical is 2 PB unique; at 8 KiB average chunks that is about
      $2.4 \times 10^{11}$ chunks x ~48 B (SHA-256 + location) ≈ 12 TB of index: an on-disk, sharded index
      with a Bloom filter or sampling in front (section 8), not RAM.
    - Monthly \$ for 10 PB logical after an assumed dedup ratio, stated explicitly. Reference:
      2 PB in S3 Standard-IA at section 13's \$12.50/TB-month ≈ \$25k/month before requests and
      retrievals.
    - Restore SLO (TB/hour) with the bottleneck named (network, decode, request rate) and how you
      test it.
    - Ransomware story: object lock mode and retention, and who can shorten it (nobody in
      compliance mode).
    - Tenant deletion via crypto-shredding with the key-backup retention problem addressed, and the
      blast radius of a KMS outage.

## 21. Resources

- Beaver, Kumar, Li, Sobel, Vajgel, "Finding a Needle in Haystack: Facebook's Photo Storage",
  OSDI 2010.
- Muralidhar et al., "f4: Facebook's Warm BLOB Storage System", OSDI 2014.
- Huang, Simitci, Xu, Ogus, Calder, Gopalan, Li, Yekhanin, "Erasure Coding in Windows Azure
  Storage", USENIX ATC 2012.
- Ghemawat, Gobioff, Leung, "The Google File System", SOSP 2003.
- Bornholt et al., "Using Lightweight Formal Methods to Validate a Key-Value Storage Node in
  Amazon S3", SOSP 2021.
- Weil et al., "CRUSH: Controlled, Scalable, Decentralized Placement of Replicated Data", SC 2006;
  and "Ceph: A Scalable, High-Performance Distributed File System", OSDI 2006.
- Cidon et al., "Copysets: Reducing the Frequency of Data Loss in Cloud Storage", USENIX ATC 2013.
- Muthitacharoen, Chen, Mazières, "A Low-Bandwidth Network File System" (LBFS), SOSP 2001.
- Xia et al., "FastCDC: a Fast and Efficient Content-Defined Chunking Approach for Data
  Deduplication", USENIX ATC 2016.
- Plank, "A Tutorial on Reed-Solomon Coding for Fault-Tolerance in RAID-like Systems",
  Software: Practice and Experience, 1997; Plank and Ding, "Note: Correction to the 1997
  Tutorial on Reed-Solomon Coding", 2003/2005.
- Bairavasundaram et al., "An Analysis of Latent Sector Errors in Disk Drives", SIGMETRICS 2007.
- Dimakis, Godfrey, Wu, Wainwright, Ramchandran, "Network Coding for Distributed Storage Systems",
  IEEE Transactions on Information Theory, 2010 (regenerating codes, MSR/MBR).
- Vajha et al., "Clay Codes: Moulding MDS Codes to Yield an MSR Code", USENIX FAST 2018.
- Rashmi et al., "A 'Hitchhiker's' Guide to Fast and Efficient Data Reconstruction in
  Erasure-coded Data Centers", SIGCOMM 2014.
- Harnik, Pinkas, Shulman-Peleg, "Side Channels in Cloud Services: Deduplication in Cloud
  Storage", IEEE Security & Privacy, 2010.
- AWS, "Summary of the Amazon S3 Service Disruption in the Northern Virginia (US-EAST-1)
  Region", 2017, [aws.amazon.com/message/41926](https://aws.amazon.com/message/41926/).
- Dropbox Tech Blog, "Inside the Magic Pocket" (2016); Backblaze, "Backblaze Vaults" (2015) and
  the quarterly Drive Stats reports.
