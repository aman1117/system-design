# Design an object storage service (Amazon S3-style)

> **Asked at:** Amazon (AWS), Microsoft (Azure Storage), Google (Cloud Storage), Dropbox, Meta, Cloudflare, Databricks, Snowflake, MinIO, Backblaze · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** core: [`blob_storage`](../blob_storage/) (manifests, erasure coding, durability math, GC, presigned URLs), [`partitioning`](../partitioning/) (range partitions, hot prefixes, splits), [`consensus`](../consensus/) (Raft per partition, linearizable reads, leases), [`storage_engines`](../storage_engines/) (LSM storage nodes, compaction); also: [`replication`](../replication/) (cross-region, anti-entropy), [`caching`](../caching/) (metadata cache, hot objects), [`security`](../security/) (HMAC signatures, envelope encryption, policies), [`reliability`](../reliability/) (throttling, shuffle sharding, cells), [`architecture`](../architecture/) (cells, multi-region), [`estimation`](../estimation/) (MTTDL), [`observability`](../observability/)
> **Prerequisite reading:** [`blob_storage`](../blob_storage/) sections 2, 3, 5, 9–11, 13 and 14 with [`object_store.hpp`](../blob_storage/object_store.hpp), [`durability.hpp`](../blob_storage/durability.hpp) and [`reed_solomon.hpp`](../blob_storage/reed_solomon.hpp); [`partitioning`](../partitioning/) sections 2, 7, 8 and 11; [`consensus`](../consensus/) sections 6, 9 and 13; [`storage_engines`](../storage_engines/) sections 6, 7 and 10.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

An object store looks like the simplest API in the cloud: `PUT key bytes`, `GET key`. Underneath
are two systems with opposite shapes. The **metadata service** is a strongly consistent, ordered
index of trillions of keys whose hardest problems are hot prefixes and LIST. The **data plane** is
exabytes of immutable bytes on millions of disks whose hardest problems are durability under
correlated failures, repair bandwidth and I/O per terabyte. Everything interesting (consistency,
durability, cost) follows from keeping them apart and from the background jobs that run forever.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: API surface, consistency, durability target, object sizes, regions | You name "metadata vs data" before drawing |
| 5–10 | Estimates: objects, metadata bytes, request mix, bandwidth, disks, IOPS | Metadata is PBs; IOPS, not capacity, is the tight resource |
| 10–15 | API: PUT/GET/LIST/multipart/versioning/conditional writes; data model | Range-partitioned key index, manifests, extents |
| 15–25 | High-level design; PUT and GET sequences | Stage then commit; a consistent read path with a cache |
| 25–42 | Deep dives: metadata partitioning and LIST, consistency, placement and EC across AZs, durability math, background jobs | Numbers from `durability.hpp`; AZ loss as the sizing event |
| 42–55 | Scaling, failures, security, SLOs, cost per TB-month, level-up | Small objects are metadata-priced; deletes are the dangerous code |
| 55–60 | Follow-ups | Calm, quantitative answers |

## 1. Clarify the problem

- **API surface?** Buckets with a flat key space; PUT, GET (with byte ranges), HEAD, DELETE, LIST
  with prefix and delimiter, multipart upload, versioning, conditional writes, presigned URLs,
  lifecycle rules, cross-region replication.
- **Consistency?** Strong read-after-write for every operation including LIST and overwrites, as S3
  has offered since December 2020. Cross-region replicas are asynchronous.
- **Durability and availability?** Design target 11 nines of annual durability per object; 99.99%
  availability for the standard class; survive the loss of a whole availability zone (AZ).
- **Object sizes?** From bytes to tens of TB (S3 raised its maximum to 50 TB in December 2025); most
  objects are small, most bytes are in large objects.
- **Scale?** One region at trillions of objects and an exabyte; multiple regions.

**Functional:** create buckets; PUT/GET/HEAD/DELETE objects; LIST by prefix with delimiter
rollups and pagination; multipart upload for large objects; versioning with delete markers;
conditional create (`If-None-Match: *`) and compare-and-swap (`If-Match: <etag>`); presigned URLs;
lifecycle transitions and expiry; cross-region replication.

**Non-functional**

| Property | Target | Why |
|---|---|---|
| Durability | 11 nines per object per year (design target): a loss chance of 10⁻¹¹ a year | The product's promise |
| Availability | 99.99% for GET/PUT in the standard class | Every other service depends on it |
| Consistency | Linearizable per key for PUT, GET, DELETE, HEAD; LIST reflects every acknowledged write | Data lakes and job frameworks need it |
| Latency | Small GET first byte p99 < 100 ms; PUT p99 < 200 ms | "Tens of milliseconds" class storage |
| Throughput | 3,500 writes/s and 5,500 reads/s per partitioned prefix, unlimited prefixes | Matches what S3 documents; scale by spreading keys |
| Fault tolerance | Lose an AZ with no data loss and no write loss | Fires and floods happen |
| Cross-region RPO | p99 replication lag < 15 minutes for replicated buckets | Disaster recovery contracts |

**Out of scope:** billing pipeline internals, the console, query-in-place (S3 Select), event
notification delivery internals (mention as a CDC consumer).

## 2. Back-of-the-envelope estimates

Assumptions for **one region** (round numbers, not AWS's figures): 10 trillion objects; 1 EB
logical (mean object 100 KB, median a few KB: a long tail of large objects holds most bytes); peak
5M requests/s split GET 3M, PUT 1M, HEAD 0.5M, DELETE 0.3M, LIST 0.2M pages; average = peak/2;
mean PUT 50 KB, mean GET 150 KB (reads skew to larger objects and ranges); 24 TB HDDs at 2% AFR
and ~120 random IOPS each.

**Traffic**

```math
\text{PUT: } 500\text{k/s} \times 86{,}400 = 43.2\text{B/day} \times 50\text{ KB} = 2.16\text{ PB/day} = 25\text{ GB/s} = 200\text{ Gb/s average}
```

```math
\text{GET: } 1.5\text{M/s} \times 150\text{ KB} = 225\text{ GB/s} = 1.8\text{ Tb/s average},\ 3.6\text{ Tb/s peak},\ 19.4\text{ PB/day}
```

With ~1.5 PB/day deleted or expired, net growth is ~0.66 PB/day, ~240 PB/year (24%).

**Metadata.** ~400 B per object version (key ~100 B, version id, ETag, size, timestamps, storage
class, checksum, wrapped encryption key, layout pointer):

```math
10^{13} \times 400\text{ B} = 4\text{ PB}, \quad \times 3 \text{ replicas} = 12\text{ PB of NVMe}, \quad \frac{4\text{ PB}}{100\text{ GB per partition}} = 40{,}000 \text{ partitions}
```

Average load per partition: $(1\text{M} + 0.3\text{M}) / 40{,}000 = 33$ writes/s and
$(3 + 0.5 + 0.2)\text{M} / 40{,}000 = 93$ reads/s. Tiny. The problem is never the average: it is
one bucket writing 50k keys/s that sort next to each other (section 6.1).

**Data plane.** With RS(10,8) across three AZs (1.8x, section 6.3): 1 EB × 1.8 = 1.8 EB raw,
**75,000 drives** of 24 TB, ~1,250 storage servers of 60 drives.

| Resource | Arithmetic | Result |
|---|---|---|
| Fleet random IOPS | 75,000 × 120 | 9M IOPS |
| Peak GET I/O demand | 3M/s × ~1.5 I/O (small objects 1 read, large ones several) | 4.5M IOPS = **50% of the fleet** |
| IOPS per TB | 120 / 24 TB | 5 IOPS/TB, falling as drives grow |
| Fleet sequential bandwidth | 75,000 × ~200 MB/s | 15 TB/s vs 225 GB/s average user reads |
| Disk failures | 75,000 × 2% / 365 | ~4 per day |
| Repair reads | 4.1 × 24 TB × 10 (RS reads $k$ per rebuilt byte) | ~1 PB/day ≈ 11 GB/s, mostly cross-AZ |
| Scrub | 24 TB at 20 MB/s per drive | 14 days per pass; 1.5 TB/s fleet-wide, local to each node |

**Front ends.** At ~5k requests/s per 32-vCPU server (TLS, signature check, streaming):
$5\text{M} / 5\text{k} = 1{,}000$, ×1.5 to survive an AZ ≈ **1,500**. NIC load is light:
3.6 Tb/s / 1,500 = 2.4 Gb/s each.

**So what.**
1. **Metadata is a 4 PB strongly consistent database** with 40,000 consensus groups: partitioning,
   splits and LIST are first-class design work, not "use a KV store".
2. **IOPS per TB is the scarce resource**, not capacity: half the fleet's random I/O is spoken for
   at peak, and every drive generation lowers IOPS per TB. Spreading and caching hot data is the
   design ("heat management").
3. **Background traffic is larger than foreground traffic:** scrub reads 7x the user read bytes,
   repair moves a PB a day. Budget for it, throttle it, and give it priorities.
4. **Erasure coding is worth an exabyte of disks:** 3x replication would need 3 EB raw, 1.2 EB more.

## 3. API design

REST over HTTPS, every request signed (section 9). Objects are immutable once written: an
"overwrite" creates a new version or replaces the pointer.

```http
PUT /photos/2026/11/18/cat.jpg HTTP/1.1
Host: my-bucket.objects.example.com
Content-Length: 182311
x-amz-checksum-crc32c: 4nE6sA==
If-None-Match: *                                   (optional: create only if absent)
Authorization: AWS4-HMAC-SHA256 Credential=AKID/20261118/eu-west-1/s3/aws4_request, SignedHeaders=..., Signature=...

200 OK   ETag: "9b2cf5..."   x-amz-version-id: 3HL4kqtJlcpXroDTDmJ.rmSpXd3dIbrHY
412 Precondition Failed      (key exists and If-None-Match: * was set, or If-Match ETag differs)
503 Slow Down                (partition over budget; retry with exponential backoff and jitter)
```

```http
GET /photos/2026/11/18/cat.jpg            Range: bytes=0-65535     -> 206 Partial Content
GET /?list-type=2&prefix=photos/2026/&delimiter=/&max-keys=1000&continuation-token=...
```

```json
{"Contents": [{"Key": "photos/2026/index.json", "Size": 912, "ETag": "\"77a1...\"", "LastModified": "2026-11-18T09:12:01Z"}],
 "CommonPrefixes": ["photos/2026/10/", "photos/2026/11/"],
 "IsTruncated": true, "NextContinuationToken": "AQID...opaque, encrypted last key + map version"}
```

**Multipart:** `POST /key?uploads` → `upload_id`; `PUT /key?partNumber=7&uploadId=...` (5 MiB to
5 GiB per part, up to 10,000 parts, any order, re-uploading a part number replaces it);
`POST /key?uploadId=...` with the ordered part list commits by concatenating manifests, copying no
bytes; ETag is `md5(md5(p1) || ... || md5(pN))-N` ([`object_store.hpp`](../blob_storage/object_store.hpp)
`complete_multipart_upload`). Unfinished uploads are billed until aborted, so lifecycle rules abort
them after N days.

**Versioning:** `GET /key?versionId=...`, `GET /?versions&prefix=...`; with versioning on,
DELETE writes a *delete marker* and older versions stay readable; `DELETE /key?versionId=...` is the
only permanent delete. **Conditional writes:** `If-None-Match: *` makes PUT a create-only operation
(write-once outputs, leader election files); `If-Match: "<etag>"` makes it a compare-and-swap, the
primitive table formats need to commit ([`34-lakehouse.md`](34-lakehouse.md)). S3 added both in
2024.

**Idempotency and retries.** A plain PUT retried after a timeout is safe in effect (the same bytes
become the latest version, at worst twice); a create-only PUT retried after a lost success returns
`412`, so clients compare the returned ETag with their own checksum. Multipart parts are idempotent
by `(upload_id, part_number)`; completion is idempotent by `upload_id`. Errors: `403`
(signature or policy), `404 NoSuchKey`, `409` (bucket state conflicts, concurrent conditional
writes), `412`, `500`/`503` (retry with jitter; [`reliability`](../reliability/) section 3).

## 4. Data model and storage choice

```text
buckets           (global directory, small consensus store, cached everywhere)
  name -> {bucket_id, account, home_region, cell, versioning, object_lock, policy, lifecycle, replication}

object index      (metadata partitions: RANGE-partitioned, Raft group per partition)
  key   = (bucket_id, object_key, version_seq DESC)
  value = {version_id, etag, size, created_ms, storage_class, is_delete_marker,
           checksum, sse: {kms_key_id, wrapped_data_key},
           layout: small  -> [(extent_id, shard_index, offset, length)]
                   large  -> [(stripe_id, length)] per 64 MiB stripe
                   parts  -> [(part_no, etag, layout)]}

extent directory  (hash-partitioned by extent_id)
  extent_id -> {state: open | sealed | coded, scheme: 3x | RS(10,8),
                shards[18]: (az, node, disk, crc), live_bytes, total_bytes, created}

uploads           (bucket_id, key, upload_id) -> {parts: part_no -> (etag, size, layout), initiated}
partition map     key range -> {raft_group, replicas[3 AZs], leader_hint, map_version}
witness           (partition_id, hash(bucket_id, key) mod 2^13) -> token (epoch, counter) (RAM only)
```

**Why range-partitioned.** LIST is "keys ≥ prefix in order, 1,000 at a time": a hash-partitioned
index would turn every LIST into a scatter-gather over 40,000 partitions. Ordered keys make LIST a
range scan on one or two partitions, at the price of hot ranges, solved by load-based splits
(6.1). This is [`partitioning`](../partitioning/) section 2 versus section 3, decided by the access
pattern.

**Why manifests and extents.** Small objects are appended into large **extents** (~1 GB) so the
storage layer erasure-codes and garbage-collects big units, not billions of tiny files (the
small-file problem, [`blob_storage`](../blob_storage/) section 12). An object's bytes sit contiguously
inside one data shard, so a healthy small GET is one disk read and no decoding: the systematic code
of [`reed_solomon.hpp`](../blob_storage/reed_solomon.hpp) stores data shards as-is. Large objects are
written as their own RS stripes. **No content-defined chunking or cross-object dedup:**
[`chunking.hpp`](../blob_storage/chunking.hpp)'s CDC pays off for sync and backup
([`11-file-sync.md`](11-file-sync.md)), but here every object is encrypted under its own data key,
so identical plaintexts are different ciphertexts, and cross-tenant dedup would leak existence
([`blob_storage`](../blob_storage/) section 8).

| Access pattern | Peak rate | Store | Key | Consistency |
|---|---|---|---|---|
| GET/HEAD metadata | 3.5M/s | front-end cache + witness, else partition leader | (bucket, key) | linearizable |
| PUT/DELETE commit | 1.3M/s | partition Raft log | (bucket, key) | linearizable, conditional |
| LIST page | 0.2M/s | partition range scan | (bucket, prefix ≥ token) | reflects acked writes |
| Object bytes | 3M reads/s, 25–50 GB/s writes | storage nodes | extent/stripe + offset | immutable |
| Placement lookup | per new extent; cached | extent directory | extent_id | strong |
| Lifecycle scan | daily, all keys | partition followers | full range | snapshot |
| Replication feed | 0.2M versions/s | partition log CDC | (bucket, key, version) | ordered per key |

**Storage nodes** are a key-value store of shards (keys = shard ids, values = bytes), an LSM index
with the data kept outside the tree to avoid rewriting it during compaction: this is the published
shape of S3's ShardStore and of WiscKey, and the LSM of [`lsm.hpp`](../storage_engines/lsm.hpp) with
values moved out.

## 5. High-level design

```mermaid
flowchart LR
    CL["Clients and SDKs"] --> LB["DNS and load balancers<br/>per AZ"]
    LB --> FE["Front ends<br/>auth, SigV4, throttles,<br/>streaming, checksums"]
    FE --> MC["Metadata cache<br/>in front ends"]
    MC -.->|"read barrier"| WIT["Witness<br/>token per partition and key bucket"]
    FE --> MD["Metadata partitions<br/>Raft groups across 3 AZs<br/>range by bucket and key"]
    MD -->|"bump token"| WIT
    FE --> PL["Extent directory<br/>placement"]
    FE --> SN["Storage nodes, 3 AZs<br/>LSM shard stores on HDD"]
    FE --> HC["Hot object cache<br/>NVMe"]
    MD -->|"CDC of commits"| LOG["Change log"]
    LOG --> REPL["Cross-region replication"]
    LOG --> NOTIF["Event notifications"]
    BG["Background fleets<br/>scrub, repair, coding,<br/>GC, lifecycle"] --> SN
    BG --> MD
    BG --> PL
    PMAP["Partition map<br/>consensus store"] -.-> FE
```

1. **Front ends** (stateless): verify the signature and policy, look up the bucket's cell, stream
   bytes in and out, compute checksums, enforce per-prefix and per-account throttles.
2. **Metadata partitions**: 40,000 Raft groups, each with one replica per AZ, owning a contiguous
   key range; a write commits when 2 of 3 AZs have it in their logs ([`raft.hpp`](../consensus/raft.hpp)).
3. **Witness**: an in-memory, replicated service whose token for a key's bucket changes on every
   write before it is acknowledged, and lets caches prove freshness (6.2).
4. **Extent directory and placement**: where each extent's shards live; placement spreads every
   stripe 6/6/6 over the three AZs and across racks within each.
5. **Storage nodes**: dumb, checksummed shard stores. **Hot cache**: NVMe for frequently read
   objects, absorbing IOPS the disks cannot give.
6. **Background fleets**: erasure-code sealed extents, scrub, repair, compact and garbage-collect
   extents, run lifecycle, replicate across regions.

**PUT: stage the bytes, then commit the pointer** ([`blob_storage`](../blob_storage/) section 2).

```mermaid
sequenceDiagram
    participant C as Client
    participant F as Front end
    participant S as Storage nodes, 3 AZs
    participant M as Partition leader
    participant W as Witness
    C->>F: PUT key, bytes, checksum, signature
    F->>F: verify SigV4 and policy, check prefix budget
    F->>S: append bytes to open extent replicas in 3 AZs
    S-->>F: fsync done in 2 AZs, third in progress
    F->>F: verify end-to-end checksum
    F->>M: commit key, layout, preconditions
    M->>M: check If-None-Match or If-Match, assign version seq
    M->>M: Raft append, majority of 3 AZs
    M->>W: bump token for partition and hash of key
    W-->>M: ok
    M-->>F: committed, version id, seq
    F-->>C: 200 ETag and version id
```

The object becomes visible once committed **and** its witness bump has completed (section 6.2),
never before its bytes are durable; a client that dies
after staging leaves only unreferenced bytes for GC. The acknowledgement requires bytes in at least
two AZs and the metadata in a Raft majority (two AZs), so it survives the loss of any one AZ.

**GET: a cache hit must be proven fresh.**

```mermaid
sequenceDiagram
    participant C as Client
    participant F as Front end
    participant W as Witness
    participant M as Partition leader
    participant S as Storage node
    C->>F: GET key, signed
    F->>F: metadata cache hit, cached token 812
    F->>W: current token for partition and hash of key
    W-->>F: token 812, cache entry is fresh
    F->>S: read extent 77, shard 4, offset, length
    S-->>F: bytes and shard CRC
    F->>F: verify CRC and object checksum
    F-->>C: 200 bytes
    Note over F,M: if the witness returns a different token, or is unreachable, read the leader instead
```

## 6. Deep dives

### 6.1 Metadata at trillions of keys: partitions, hot prefixes and LIST

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Hash(bucket, key) | Uniform spread | No hot ranges for sequential keys | LIST scatters to every partition; no ordered scans | KV stores without LIST |
| Range by (bucket, key), static | Pre-split ranges | Ordered scans | Skew; one bucket's prefix outgrows a range | Small fixed workloads |
| **Range with size- and load-based splits** | Split a range at its median key when it exceeds ~100 GB or its request budget; merge cold neighbours | Ordered LIST, adapts to hot prefixes | Splits take time; sequential keys keep hitting the last range | **Default** |
| Client-side hash prefixes | Applications write `logs/{hash % 16}/2026-11-18/...` | Parallel ranges for sequential writers | Time-ordered LIST needs 16 parallel lists merged | Write-heavy log and event buckets |

**Choice: range partitions that split by size and load, plus guidance to spread sequential keys.**
Each partition's request budget is what S3 documents per partitioned prefix: 3,500
PUT/COPY/POST/DELETE and 5,500 GET/HEAD per second. A Raft group with batching can commit more, but
the budget leaves headroom for compaction, splits and a slow replica. When a range stays over budget
it splits at its median *request* key; front ends return `503 Slow Down` while it does, and clients
back off with jitter. Front ends cache the partition map and learn about splits from "moved"
replies, the stale-map-and-redirect protocol of `Cluster` and `Client` in
[`rebalance.hpp`](../partitioning/rebalance.hpp).

**Sequential keys defeat splitting.** A bucket writing 50k objects/s named
`logs/2026-11-18T09:12:01.123Z-...` sends every new key to the *last* range: split it and the
writes follow the new last range. `hot_spot_share` in [`rebalance.hpp`](../partitioning/rebalance.hpp)
shows exactly this: under range partitioning the hot spot moves, it never spreads. The fix is in the
key: a hash prefix with $\lceil 50{,}000 / 3{,}500 \rceil = 15$ or more buckets. The cost is paid by
LIST-by-time, which now merges 16 ordered streams: decide with the application owner which access
pattern deserves the ordering.

**LIST semantics.** `prefix` + `continuation-token` is a range scan from `max(prefix, token)`; a page
holds at most 1,000 entries; the token is the last key returned (encrypted, with the partition-map
version so a split during pagination is detected). With `delimiter=/`, the scan rolls keys up to
the next delimiter into `CommonPrefixes` and **skips** the rest of that subtree by seeking to
`prefix + child + '/' + 0xFF`: cost grows with the number of distinct children, not keys, which is
how a "directory" with a billion objects lists its 30 subfolders in one page. Each page is served by
the partition leader (or a follower after a ReadIndex round in which the leader notes its commit
index and replies, with its *visible* index, once that has reached it: the highest log index at or
below which every write is visible, its witness bump completed or its hold ended by an epoch
advance (6.2). The follower then serves the page from its snapshot at exactly that index (the LSM
keeps sequence numbers), not from whatever it has applied since, because bumps complete out of
order and an entry above the visible index may still be invisible to a GET,
[`consensus`](../consensus/) section 9), so it includes every write acknowledged before the page
was requested and none that a GET cannot see yet; a multi-page LIST is **not** a snapshot across pages. Versioned buckets make LIST
skip non-current versions and delete markers, so a key with a million versions or a prefix full of
markers lists slowly: lifecycle rules that expire non-current versions keep LIST fast.

**Listing a billion keys** at 1,000 per page and ~20 ms per page is $10^6 \times 20$ ms = 5.6 hours
sequentially. Parallelize by splitting the key space at known boundaries (or the partition map's
ranges), or use a daily **inventory** (a batch export of the index as columnar files) when the
consumer is analytics, not an interactive caller.

### 6.2 Strong read-after-write consistency for metadata

Bytes are immutable and written before the commit, so consistency is purely a metadata property:
"the key → version pointer is linearizable" (the toy's atomic `commit()` in
[`object_store.hpp`](../blob_storage/object_store.hpp)). Writes are easy: one Raft log per partition
orders them, conditions are checked by the leader at apply time. Reads are the problem, because
3.5M/s of them should not all go to partition leaders across AZs.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Read the leader | Every GET/HEAD/LIST hits the partition leader | Linearizable, simple | Leader load, cross-AZ hop for 2/3 of requests | LIST, cache misses |
| Follower read + ReadIndex | Follower asks the leader for its commit index, waits until applied | Spreads load | Still a round trip to the leader | Lifecycle scans, LIST offload |
| Leader leases | Leader serves reads locally while its lease is valid | No extra round trip | Correctness depends on bounded clock drift ([`lock.hpp`](../consensus/lock.hpp) shows what pauses do) | Inside the partition |
| TTL cache in front ends | Serve cached metadata for N seconds | Fast | Eventually consistent: S3's behaviour before 2020 for overwrites and LIST | Never for the default contract |
| **Cache + witness (read barrier)** | A write bumps its key bucket's token in an in-memory witness before it is acknowledged; a cache fill reads the token before the leader, and the entry is served only while the witness still holds that token | Cache hit rates with linearizable reads | A new service on the read path; must be correct under every interleaving | **Default for GET/HEAD** |

**Choice: leaders with leases for writes and LIST, front-end caches gated by a witness for GET and
HEAD.** This is the structure Werner Vogels described for S3's 2020 change (a witness notified of
every write that acts as a read barrier for the metadata cache), implemented here in the simplest
safe form:

- **Key the witness by (partition, hash(key) mod $2^{13}$)** and store an opaque **token**
  (epoch, counter) per bucket: 40,000 partitions × 8,192 buckets = $3.3 \times 10^8$ buckets × 8 B
  = 2.6 GB of RAM per replica set. Every write's leader bumps the counter of its bucket after the
  Raft commit and before acknowledging. Raw per-partition sequence numbers would not work as a
  barrier: a bucket mixes ~30,000 keys ($10^{13} / 3.3 \times 10^8$), and comparing one key's
  cached sequence with a bucket maximum fed by other keys almost never matches.
- **Fill order: token first, then the leader.** A write that lands between the two reads shows why:

  ```text
  leader first (wrong)               token first (right)
  read leader: v1                    read token: 7
  write v2, token 7 -> 8             write v2, token 7 -> 8
  read token: 8                      read leader: v2
  cache (v1, 8): the stale v1        cache (v2, 7): the next check sees 8,
  is served as fresh                 one harmless extra miss
  ```

  On a miss the front end reads the witness token
  $T$, *then* reads the leader, and caches (value, $T$). A hit is served only while the witness
  still returns exactly $T$. Any write that becomes visible after the token read either changes the
  token or, if a higher log index already set the counter, was committed before the token read, so
  the leader read covers it and waits for its bump; any write visible before the token read is
  already in the leader read. Reading the leader first would let a
  write slip in between and be cached under its own new token, which is a stale read.
- **Entry lifetime, and what it does to hit rate.** Any write to any of a bucket's keys invalidates
  the whole bucket. At the average peak load of 33 writes/s per partition (section 2), shared by its
  8,192 buckets, each bucket is
  written every $8{,}192 / 33 \approx 250$ s (equivalently $3.3 \times 10^8$ buckets / 1.3M
  writes/s), so an entry lives ~4 minutes (~8 at average load). The cache therefore absorbs keys
  re-read within minutes, the hot objects that would overload a leader, and the long tail misses
  and goes to the leader (93 reads/s per partition, far under 5,500). A partition at its 3,500
  writes/s budget invalidates each bucket every ~2.3 s, so its reads mostly go to the leader;
  give hot partitions more bucket bits ($2^{16}$ buckets → ~19 s) if that leader runs hot.
- A collision only makes an entry look stale, causing a harmless extra leader read; it can never
  make a stale entry look fresh, because the token for a key's bucket changes on every write to
  that key before the write is acknowledged.
- **Witness unavailable → bypass the cache**, never serve unproven entries: the failure mode is
  extra leader load, not stale reads. A restarted witness serves only under a **new epoch** that each
  partition's leader records (and waits out the old leases for) before it serves, so every token it returns differs from every cached
  token: the whole cache is invalidated at once and refills through the leaders.
- **A write is visible only after its bump.** The leader serves a committed write only once its
  witness bump has completed; a leader read (a GET/HEAD miss, a precondition check or a LIST page)
  that covers a committed write whose bump is still pending waits for it. Otherwise a miss could
  read the new value from the leader while a later hit still matches the old $T$ and returns the old
  value: new, then old, which is read-after-write consistent but not linearizable. The write takes
  effect when it becomes visible: when its bump completes or, after an epoch advance, when the hold
  below ends.
- **Witness replication: epochs with a recorded replica set.** Each epoch of a partition's witness
  is recorded in the consensus store with its replica set, and every replica's counters for that
  partition start together at that epoch, so replicas of one epoch differ only while a bump is in
  flight, when its write is not yet visible. **Only the partition's Raft leader writes the epoch record** (a compare-and-set on the previous
  epoch that also carries the leader's Raft term and is rejected for a term lower than the recorded
  one, so a deposed leader cannot overwrite its successor's epoch and replica set; a leader whose
  CAS fails steps down if superseded) and it sends every bump to the replica set it
  wrote; a replica answers reads only while it holds a short **lease** (e.g. 2 s) on the partition's
  current epoch from the consensus store. A bump goes to **every** replica of the current epoch (write-all/read-one)
  and carries that epoch and the write's log index; a replica ignores a bump for any other epoch and
  sets the bucket's counter to max(counter, index), so a late or duplicated bump can never make
  replicas of one epoch diverge. **Every epoch advance follows one rule:** the leader writes the new epoch and
  replica set (one consensus write, which also stops lease renewals for the old epoch), then **holds
  the acknowledgement and the visibility of every write to that partition**, including writes already
  committed, until the old epoch's leases have expired: the advance time plus the maximum lease plus
  the clock-drift bound. The leader advances when a bump times out (the new set leaves the slow
  replica out; a cut-off replica that front ends can still reach has stopped answering by then, so
  they bypass the cache for that partition), when a replica that missed bumps (partition, restart)
  asks to rejoin (the new set includes it, with fresh counters for all), and when a whole witness
  restarts (its replicas register and wait; they never record an epoch themselves). Cost: a write
  that hits a slow witness replica waits timeout + one consensus write + maximum lease + drift bound
  (~2.5 s, a rare blip against the PUT p99 target); reads never trust an unbumped token.
- **Leader failover advances the epoch too.** A new Raft leader cannot know which of its
  predecessor's committed writes finished their bumps: the old leader may have died after the commit
  and before, or midway through, a bump, leaving the token unchanged or the replicas disagreeing.
  Before it serves any read, precondition check or acknowledgement, the new leader advances the
  witness epoch and waits out the old epoch's leases, by the rule above. Every cached token for the
  partition is then stale and refills through the leader; the wait (consensus write + lease + drift, ~2.3 s) starts after the
  election, because old leases renew until the new epoch is written, so the partition's blip grows
  from ~1–2 s to ~3.3–4.3 s.
- **Splits and merges advance the epoch too.** A hit never reaches the leader, so it never gets the
  "moved" reply that would reveal a split: the front end would keep checking the source
  partition's token while writes to the key bump the new partition's. A split or merge therefore
  advances every source partition's epoch by the rule above, new partitions take their first epoch
  from the same consensus-store sequence (epoch values never repeat across partitions), and a
  stale-map hit sees a new epoch, misses, and is redirected on refill.
- Delete is a write like any other: a GET after DELETE sees a different witness token, reads the
  leader and returns `404`.
- Prove it, do not argue it: S3's team reported model checking and proofs for its protocol; in an
  interview, say you would check histories with a linearizability checker like
  [`linearizability.hpp`](../consensus/linearizability.hpp) under fault injection.

The cost of strong consistency, made concrete: one extra in-memory round trip per cached GET
(~0.2–0.5 ms in-AZ), witness RAM, and a leader read on every miss. Nothing on the data plane.

### 6.3 Data placement and erasure coding across AZs

RS($k$, $m$) cuts a stripe into $k$ data shards and adds $m$ parity shards, and *any* $k$ of these
$n = k + m$ shards give everything back. The smallest case stores the numbers $a$, $b$ and $a + b$: any two
of the three give you both. The requirement "survive an AZ" decides the code: a stripe spread $n/3$ per AZ
loses $n/3$ shards
when an AZ disappears, so the parity count must exceed that.

| Option | Layout | Overhead | Tolerates | Repair reads per byte | Pros | Cons |
|---|---|---|---|---|---|---|
| 3x replication | 1 copy per AZ | 3.0x | AZ + 1 disk | 1 | Fast writes, reads and repair | 3 EB raw for 1 EB |
| RS(10,4) in one AZ | 14 shards, single AZ | 1.4x | 4 disks, no AZ | 10 | Cheapest durable code | Dies with the AZ (a "one-zone" class) |
| f4-style XOR | RS(10,4) in two AZs, XOR of the two in a third | 2.1x | AZ + 4 disks per AZ | 10 locally | Reads stay in one AZ | Two coded copies to manage; XOR decode on AZ loss |
| RS(9,6) | 15 shards, 5/5/5 | 1.67x | AZ + 1 disk | 9 | Cheap | AZ + 1 is thin while an AZ is gone |
| **RS(10,8)** | 18 shards, 6/6/6 | **1.8x** | **AZ + 2 disks** | 10 (1.67 for an AZ rebuild: 10 reads give 6 shards) | Survives an AZ and two more failures | Every large read is 2/3 cross-AZ; 18-way fan-out |

**Durability under independent failures** (`durability.mttdl` and `mttr_hours` in
[`durability.hpp`](../blob_storage/durability.hpp): AFR 2%, 24 TB drives, 100 rebuild helpers at
50 MB/s each, 30 minutes to detect). MTTDL is the mean time to data loss of one stripe; a loss in one year
has the chance 1 year ÷ MTTDL, and 10⁻¹² is 12 nines:

| Scheme | MTTR | Nines per stripe-year |
|---|---|---|
| 3x replication | 1.8 h | 12.0 |
| RS(10,4) | 13.8 h | 15.7 |
| RS(10,8) | 13.8 h | 32.0 |

Every scheme here clears 11 nines when disks fail independently; **independent failures do not size
this design.** Two things do:

**1. The fleet, not the stripe.** 11 nines per object per year at $10^{13}$ objects is a budget of
$10^{13} \times 10^{-11} = 100$ **lost objects per year** for the region. Objects live in ~1 GB
extents of ~10,000 objects each, so losses arrive in batches: one lost extent spends a century of
budget.

**2. A destroyed AZ** (fire, flood: datacenter fires have happened, OVHcloud's Strasbourg site in
2021 being a public example). Afterwards every stripe runs on the shards in two AZs until capacity is
rebuilt. Bandwidth is not the binding limit (rebuilding a stripe's 6 lost shards reads 10 of its 12
survivors once, 1.67 bytes per byte rebuilt, so ~600 PB takes ~5 days at 2.5 TB/s from 50,000
surviving drives); spare *capacity* for those 600 PB is, so plan for months. Expected extent losses
over 90 days on two AZs, with prioritized
repair (stripes at their last margin rebuilt within ~6 h), from `durability.mttdl` on the surviving
shards, with $P = 1 - e^{-t/\text{MTTDL}} \approx t/\text{MTTDL}$ for $t$ = 90 days = 2,160 h:

| Scheme | Shards left, tolerates | P(stripe lost in 90 days) | × $10^9$ extents | Objects lost |
|---|---|---|---|---|
| 3x replication | 2, 1 more | $1.4 \times 10^{-7}$ | 138 | ~1.4M |
| RS(9,6) | 10, 1 more | $6.2 \times 10^{-6}$ | 6,200 | ~62M |
| **RS(10,8)** | 12, 2 more | $6.3 \times 10^{-10}$ | 0.6 | ~6,000 |

Weight by an assumed $10^{-3}$ chance per year that an AZ is destroyed: 3x replication spends
~1,400 objects per year of a 100-object budget, RS(10,8) ~6. **The extra parity is bought for the
AZ-loss scenario**, and it is cheaper than replication by 1.2 EB of disk.

**Choice: replicate on write, RS(10,8) after sealing; large objects coded inline.** Small PUTs
append to open extents replicated 3x (one per AZ): low latency, sequential writes, and fresh data
(the hottest) is served from replicas without decoding. When an extent reaches ~1 GB or an hour it
seals; a coding job writes the 18 shards, verifies them by decoding, flips the extent's directory
entry and deletes the replicas. Objects over ~64 MiB skip the buffer and are striped directly as
RS(10,8) by the front end, avoiding a second write of the bytes that dominate volume. Placement uses
rendezvous hashing over nodes with failure-domain constraints (`ChunkStore.place` in
[`object_store.hpp`](../blob_storage/object_store.hpp)) and limits how many distinct node sets stripes
use (copysets, [`blob_storage`](../blob_storage/) section 3): the narrower the set of node
combinations that hold data, the fewer extents a burst of simultaneous node failures can kill,
which is the correlated case the Markov model above ignores. The price is slower rebuilds, since
fewer peers share each dead node's data, so tune the scatter width rather than maximizing it.

**The AZ outage you will actually see is temporary, and it is an IOPS event.** With one AZ down, a
small object whose data shard is there must be decoded from 10 other shards: 10 I/Os instead of 1.
If a third of the HDD-served GETs (after an NVMe hot cache absorbs ~40%) become degraded:
1.8M × (2/3 × 1.5 + 1/3 × 10) ≈ 7.8M IOPS against the 6M the two
surviving AZs have. Plan the degraded mode: grow the hot cache's share, shed lower-priority traffic
(LIST-heavy batch, lifecycle, scrub) first, and keep recently written objects in their replicated
form longer, since they are the most read.

### 6.4 Background work: scrubbing, repair, garbage collection and lifecycle

Durability is a process, not a replication factor. Four fleets run forever:

- **Scrub.** Read every shard, verify its CRC: a mismatch turns the shard into an erasure that the
  code repairs like a dead disk (`scrub`, `repair` and `_healthy_shards` in
  [`object_store.hpp`](../blob_storage/object_store.hpp); latent sector errors are a few percent of
  disks, [`blob_storage`](../blob_storage/) section 14). At 20 MB/s per drive a pass takes 14 days;
  an undetected bad shard silently removes one unit of redundancy, so scrub rate is a durability
  knob.
- **Repair, by priority.** Queue stripes by remaining margin: a stripe that has lost 7 of 18 shards
  is repaired before 10,000 stripes that lost 1. The steady state is ~4 dead drives a day and ~1 PB of
  repair reads; throttle against foreground IOPS, and spread each dead drive's rebuild over hundreds
  of helpers because MTTR enters durability squared or worse: with $f$ tolerated losses the loss chance grows
  as $\text{MTTR}^f$, so twice the repair time is 4x the risk for 3 copies ($f$ = 2) and 256x for RS(10,8)
  (section 3 of [`blob_storage`](../blob_storage/)).
- **Garbage collection.** A DELETE removes a pointer; the bytes are reclaimed when their extent is
  compacted. Track live bytes per extent; when an extent falls below a threshold, copy its live
  objects into a new extent (updating each pointer with a conditional write on the version so a
  concurrent overwrite wins), then retire the old extent after a grace period. The threshold is a
  RUM trade-off ([`storage_engines`](../storage_engines/) section 10): compacting at 50% live writes
  one byte per byte reclaimed (~1.5 PB/day of rewrites for our deletes); at 30% live, 0.43 bytes
  per byte reclaimed (live ÷ dead = 0.3 ÷ 0.7) but up to 70% of an extent wasted. An independent
  mark-and-sweep audit
  (`referenced_digests` in [`object_store.hpp`](../blob_storage/object_store.hpp)) checks every
  extent's live bytes against a scan of the index before anything is physically deleted.
- **Lifecycle.** A daily scanner per partition (100 GB at 200 MB/s ≈ 500 s on a follower) evaluates
  rules: expire, delete non-current versions, abort old multipart uploads, transition classes.
  Infrequent-access classes reuse the same media with different pricing (minimum durations, minimum
  billable size, retrieval fees); archive classes rewrite data into a wider code on denser,
  cheaper, slower media. Tracking "last accessed" for automatic tiering must not turn every GET into
  a metadata write: derive it from sampled access logs in batch.

| GC option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Delete bytes synchronously | DELETE frees space immediately | Simple accounting | Rewrites extents on the request path; no undo | Never at scale |
| Refcounts per extent | +/− live bytes on commit and delete | Incremental, cheap | A lost decrement leaks, a double one destroys | **Online accounting** |
| Mark and sweep | Scan the index, recompute live sets | Obviously correct | Scans 10¹³ keys | **Audit before physical deletion** |
| Grace period + soft delete | Retire extents, delete after N days | Undo window for GC bugs | Space held longer | **Always** |

**The dedup-free race still exists.** A multipart part or a staged PUT references bytes that no
committed manifest does yet: GC must treat extents with in-flight uploads as live (the grace-period
fix of [`blob_storage`](../blob_storage/) section 9, reproduced in `object_store.hpp`'s check).

### 6.5 Throughput, presigned URLs and auth on the hot path

**Per-prefix throughput math.** A client needing 55,000 GET/s from one dataset needs at least
$55{,}000 / 5{,}500 = 10$ partitions' worth of key ranges; a training job reading 1 billion small
files at 100k GET/s needs ~19, and its keys should be spread from the start rather than discovered
by `503`s. Per-connection bandwidth is modest, so large objects are read with parallel byte-range
GETs (AWS guidance is ranges of roughly 8–16 MB) and written with parallel multipart parts: a
50 GB object in 16 MiB parts is ~3,000 independent, retryable requests.

**Signatures without a database call.** Every request carries an HMAC-SHA256 signature over a
canonical form of the request (method, path, query, signed headers, payload hash). The signing key
is derived by chaining HMACs over the date, region, service and a fixed string, so front ends cache
one derived key per (access key, day, region) and verify locally in microseconds; the only remote
call is fetching the secret on a cache miss. **Presigned URLs** are the same signature placed in the
query string with an expiry (SigV4 caps it at 7 days): your API authorizes, signs `(method, bucket,
key, expiry)` and hands the URL to a browser that uploads straight to storage (`presign` and
`verify_presigned` in [`object_store.hpp`](../blob_storage/object_store.hpp)). A presigned URL is a
bearer token: scope it to one key and method, keep expiries in minutes, and know that the only
revocation is revoking the credential that signed it, which is why short-lived role credentials sign
better than long-lived user keys.

**Policy evaluation** (account policies, bucket policies, access points): default deny, an explicit
deny anywhere wins, then any allow. Evaluate it in the front end from cached, versioned policy
documents; a policy change propagates within seconds and the cache must never extend access beyond
the new policy for longer than that bound.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x objects (100T in a region) | 40 PB of metadata, 400,000 partitions, witness RAM | More metadata nodes; coarser witness buckets per partition; partition map stays small (400,000 ranges × ~100 B = 40 MB) |
| 10x small-object PUTs | Metadata write rate, per-object overhead | Batching in Raft, bigger open-extent buffers; minimum billable size so pricing follows cost |
| Bigger drives (24 → 50+ TB) | IOPS per TB halves, repair time doubles | More NVMe hot cache, wider spreading of each bucket over drives, more helpers per rebuild, LRC-style local repair for single failures ([`blob_storage`](../blob_storage/) section 6) |
| Analytics and ML readers | Huge LIST and GET fan-out bursts | Inventory exports, prefix design guidance, request-rate auto-scaling ahead of known jobs |
| One region's blast radius | A bad deploy or command takes down every bucket | **Cells:** split the region into independent cells (metadata partitions, storage, front ends), buckets assigned to cells, deploys cell by cell ([`architecture`](../architecture/) section 10, [`cells.hpp`](../architecture/cells.hpp)) |

**Multi-region replication.** Strong consistency is per region; replication is asynchronous and
per bucket. Each partition's committed log is the change feed (CDC, [`messaging`](../messaging/)
section 12); replication workers copy each new version (bytes, then metadata with the same version
id) to the destination bucket. RPO is the replication lag: alert on the age of the oldest
unreplicated version, target p99 < 15 minutes (the shape of S3 Replication Time Control). Bandwidth:
if 20% of ingest is replicated, $0.2 \times 2.16 = 0.43$ PB/day ≈ 40 Gb/s between regions. Delete
markers are replicated only if asked; permanent version deletes are not, which is what protects
replicas from a mistaken or malicious bulk delete. Verify replicas with Merkle trees over key
ranges ([`merkle.hpp`](../replication/merkle.hpp)) rather than full scans. Two-way replication for
active-active buckets resolves concurrent writes to one key by last-writer-wins on a hybrid
logical clock ([`clocks.hpp`](../replication/clocks.hpp)): convergent, but one write silently loses,
so keep each key written in one region.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Disk dies (~4/day) | Heartbeats, I/O errors | Prioritized RS repair from many helpers | None |
| Silent corruption | Scrub CRC, read-path CRC, end-to-end checksum | Treat as erasure, rebuild; alert on rate spikes by drive model | None |
| Storage node or rack loss | Heartbeats | Degraded reads decode from others; repair | Slower reads for affected objects |
| AZ outage | Multi-signal health | Raft majority in 2 AZs keeps writing; degraded reads; shed background work | Higher latency, possible `503`s |
| AZ destroyed | As above, permanent | RS(10,8) tolerates 2 more per stripe; rebuild capacity over months | None if capacity is restored in time |
| Partition leader dies | Raft election timeout | New leader in ~1–2 s; it advances the witness epoch and waits out the old leases (~2.3 s, after the election) before serving, because it cannot know which bumps its predecessor finished; front ends retry | ~3.3–4.3 s of `503`s and held requests on that key range; that partition's cache entries all miss once |
| Hot prefix | Partition budget exceeded | Load-based split, `503 Slow Down`, client backoff | Throttled writer only |
| Witness unavailable | Health checks | Bypass cache, read leaders | Higher leader load, no stale reads |
| Witness replica lags or is partitioned | Bump not acknowledged within the timeout (write latency = timeout + consensus write + max lease + drift) | Leader advances the partition's witness epoch without that replica, holds acks and visibility of the partition's writes until the old leases expire, then acknowledges; the lagging replica stops answering and rejoins through a later epoch | That partition's cache entries all miss once; no stale reads |
| GC or lifecycle bug | Deletion rate vs delete-request rate, audit mismatch | Grace period, soft delete, kill switch, rate limits on deletion | Recoverable if caught within the grace period |
| Operator command removes too much capacity | Capacity floors in tooling | Tools refuse to go below safe minimums; staged, rate-limited removal | Avoided outage (S3 2017) |
| Replication lag spike | Oldest unreplicated age | Scale workers; prioritize buckets with RTC-style SLAs | RPO temporarily higher |

The 2017 S3 outage is the one to know: a mistyped command removed more servers than intended from
the index and placement subsystems in us-east-1; restarting them at that size took hours, and
much of the internet that depended on S3 failed with it. AWS's fixes (capacity floors in tools,
faster restarts by splitting the index into smaller cells) are this table's last two rows
([`../case_studies/postmortems.md`](../case_studies/postmortems.md)).

## 9. Security, privacy and abuse

- **Authentication:** SigV4-style request signing (6.5); temporary credentials from a token
  service; mTLS between internal services ([`security`](../security/) section 6).
- **Authorization:** default deny, explicit deny wins; **public access blocked by default** on new
  buckets (S3 made Block Public Access and disabled ACLs the default for new buckets in 2023),
  because misconfigured public buckets are the classic cloud data leak.
- **Encryption at rest:** envelope encryption with a data key per object wrapped by a KMS key
  ([`envelope.hpp`](../security/envelope.hpp)); deleting a tenant's key crypto-shreds every shard,
  replica and backup; S3 encrypts all new objects by default since January 2023.
- **Integrity:** client checksums (CRC32C, SHA-256) verified before commit and stored with the
  object; CRCs catch accidents, signatures and AEAD tags catch attackers.
- **Immutability:** Object Lock (WORM) with governance and compliance modes, legal holds; versioning
  plus MFA delete; replication to another account against credential compromise.
- **Abuse:** malware and phishing hosted in public buckets (scan, takedown flow), presigned URL
  leakage (short expiries), request floods against one bucket (per-bucket throttles), noisy
  tenants (shuffle-sharded front ends, [`shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp)).

## 10. Observability and SLOs

| SLI | SLO / alert | Why |
|---|---|---|
| Request success (non-throttle 5xx) per operation | 99.99% monthly | The availability contract |
| Small GET first-byte latency | p99 < 100 ms per AZ | Interactive workloads |
| Stripes at each redundancy margin | Page if any stripe is at margin ≤ 1 | Durability is a live number |
| Repair backlog (bytes, oldest age) | Age < 24 h | MTTR drives nines |
| Scrub coverage | Oldest unscrubbed shard < 21 days | Latent errors |
| Physical deletions vs logical deletes | Ratio within band; page on spikes | GC bugs destroy data |
| Partition budget utilization, split rate | Alert at 80% sustained | Hot prefixes |
| Witness check hit rate and leader read rate | Baseline per cell | Consistency path health |
| Replication lag | p99 oldest unreplicated < 15 min | RPO |

Durability cannot be observed by waiting for losses; observe its inputs (margins, backlog, scrub
age, failure rates by drive model) and burn-rate-alert on them
([`slo.hpp`](../observability/slo.hpp)).

## 11. Cost

Prices: canonical VM ~\$140/month per 4 vCPU, so a 32-vCPU front end ≈ \$1,120/month;
cross-region transfer at the canonical cross-AZ figure of \$0.02/GB used as a proxy. **Deviations,
stated:** owned HDD capacity at an assumed **\$5 per raw TB-month fully loaded** (drives, servers,
power, space, network, people; the figure [`blob_storage`](../blob_storage/) section 13 uses);
metadata nodes (32 vCPU, 30 TB NVMe) at an assumed \$2,500/month; NVMe cache at \$30 per TB-month.

| Component | Arithmetic | ≈ \$/month |
|---|---|---|
| Data, RS(10,8) | 1 EB × 1.8 = 1.8M raw TB × \$5 | 9,000,000 |
| Metadata partitions | 12 PB / 30 TB = 400 nodes × \$2,500 | 1,000,000 |
| Front ends | 1,500 × \$1,120 | 1,680,000 |
| Background fleets (coding, scrub coordination, GC, lifecycle, replication workers) | ~300 × \$1,120 | 336,000 |
| NVMe hot cache | 2 PB × \$30 | 60,000 |
| Cross-region replication | 0.43 PB/day × 30 = 13 PB × \$0.02/GB | 260,000 |
| **Total** | | **≈ 12.3M** |

**≈ \$12.3 per logical TB-month**, against a list price of ~\$23/TB-month for S3 Standard storage
(before request and egress fees). Data is ~73% of the cost, so the levers are: the code's overhead
(1.8x to ~1.5x would save \$1.5M/month, at the price of AZ tolerance), drive density, cold tiers
on cheaper media, and compaction thresholds. Had you used 3x replication: 3.0 × 1M TB × \$5 = \$15M for
data alone.

**Small objects are metadata-priced.** Metadata costs \$2,500 ÷ 30 TB ≈ \$83 per
TB-month of NVMe, and each object carries ~1.2 KB of it (3 replicas × 400 B). An object of size $s$ costs as
much to index as to store when

```math
\text{metadata} = 1.2\text{ KB} \times \$83/\text{TB} \quad\text{vs}\quad \text{data} = 1.8 \times s \times \$5/\text{TB} \quad\Rightarrow\quad s^{*} = \frac{1.2 \times 83}{1.8 \times 5} \approx 11\text{ KB}
```

Below ~11 KB an object costs more to *index* than to store; at 1 KB the metadata is 11x the data.
That is why object stores charge per request and set minimum billable sizes on some classes
(S3 Standard-IA bills at least 128 KB per object), and why a workload of billions of 1 KB objects
should pack them (variant 4).

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | PUT/GET over a blob store and a DB | Full API with LIST, multipart, versioning, conditional writes; durability and consistency targets | Frames consistency as a metadata property and durability as a process; names AZ loss as the sizing event |
| Data & storage | Metadata in "a NoSQL DB", files on disks | Range-partitioned index with Raft per partition; extents and manifests; RS codes | Placement and code derived from AZ math; small-object economics; inventory vs LIST |
| Scaling | More servers | Load-based splits, per-prefix budgets, hot-prefix guidance | IOPS per TB as the long-term constraint; heat management; cells |
| Failure handling | Replication | Scrub, prioritized repair, grace-period GC | Degraded-read IOPS storm in an AZ outage; capacity floors; GC audits; correctness tooling (model checking) |
| Cost / operability | Price per GB | \$/TB-month with overhead | Cost per logical TB from raw \$, metadata vs data crossover, request pricing rationale |
| Evolution | Adds features | Cross-region replication, lifecycle | Single-AZ low-latency tier, hierarchical namespaces, strong consistency retrofit without regressions |

Principal-only insights:

- **Consistency lives in the metadata; durability lives in the background.** Immutable bytes make
  strong consistency a property of one ordered index and its cache protocol; durability is the
  steady-state of scrub, repair and audits racing disk failures.
- **The AZ-loss scenario sizes parity, not disk AFR.** Under independent failures every reasonable
  code exceeds 11 nines; the fleet budget (100 objects/year here) is spent when an AZ is destroyed and
  the region runs on two for months.
- **IOPS per terabyte only goes down.** Each drive generation adds capacity, not seeks. Plan the
  fleet by I/O, spread every bucket over many drives, and treat the hot cache as part of the
  durability-era design, not an add-on.
- **The code that deletes is the most dangerous code you own.** GC, lifecycle, compaction and
  capacity removal: soft deletes, grace periods, independent audits, rate limits and floors.
- **What not to build:** global strong consistency across regions (a cross-region RTT on every PUT
  for a contract almost nobody needs), content dedup in a general object store, and a POSIX layer
  in the core: offer it as a separate tier.

## 13. Common mistakes and red flags

- Hash-partitioning the key index and then hand-waving LIST.
- "Use Cassandra for metadata" with eventual consistency, while promising read-after-write.
- Writing metadata before bytes are durable (visible objects with missing data).
- Quoting 11 nines from 3x replication without the fleet view or correlated failures.
- Erasure coding small objects one by one (14–18 I/Os and index entries per object).
- Ignoring repair bandwidth, scrub, and the IOPS budget of HDDs.
- Synchronous cross-region replication on the PUT path.
- Hard deletes and eager GC; no audit; no capacity floors in operator tools.
- Presigned URLs with long expiries treated as revocable.

## 14. Follow-up questions

1. Why not hash-partition the metadata to avoid hot ranges?
   <details><summary>Answer</summary>

   LIST needs ordered iteration: with hashing, a page of 1,000 keys under a prefix requires asking
   every one of 40,000 partitions and merging. Range partitioning keeps a page on one or two
   partitions; hot ranges are handled by load-based splits and, for strictly sequential keys, by
   hash prefixes chosen by the application, which knows whether time-ordered listing matters.

   </details>

2. A client gets `503 Slow Down`. What is happening and what should it do?
   <details><summary>Answer</summary>

   Its requests to one key range exceed that partition's budget (on the order of 3,500 writes or
   5,500 reads per second) and the range is splitting or cannot split further (sequential keys).
   Retry with exponential backoff and full jitter, ramp gradually, and spread keys across prefixes;
   a retry storm without jitter keeps the partition saturated ([`metastable.hpp`](../reliability/metastable.hpp)).

   </details>

3. How do you guarantee a PUT is never visible with missing bytes?
   <details><summary>Answer</summary>

   Stage then commit: bytes are written and fsynced in at least two AZs and their checksum verified
   before the metadata commit makes the key point at them. A crash between the two leaves
   unreferenced bytes for GC, never a visible broken object. GC treats extents with in-flight
   uploads as live and deletes only after a grace period.

   </details>

4. Two clients PUT the same key at the same time. What happens, and how can one avoid clobbering the other?
   <details><summary>Answer</summary>

   Both commit through the partition's Raft log; the later commit becomes the current version
   (with versioning, both versions exist). To avoid clobbering, the client reads the ETag and writes
   with `If-Match: <etag>`: the leader checks it at apply time and returns `412` to the loser. For
   create-only semantics use `If-None-Match: *`.

   </details>

5. Show the durability math for 11 nines.
   <details><summary>Answer</summary>

   Model each stripe as a Markov chain with $i$ of its $n$ shards lost: failures at $(n-i)\lambda$, repairs
   at $i\mu$ ($\lambda$ = failures per hour of one disk, $\mu$ = 1/MTTR). Start with two copies: one of them
   fails after $1/(2\lambda)$ hours on average, and the other fails before the repair ends in only a fraction
   $\lambda/\mu$ of the cases, so $\text{MTTDL} \approx \mu/(2\lambda^2)$. Every extra tolerated failure is one
   more such race. For $f$ tolerated failures
   $\text{MTTDL} \approx f! \mu^f (n-f-1)! / (n! \lambda^{f+1})$, so each tolerated failure
   multiplies MTTDL by about $\mu/\lambda$. With AFR 2% ($\lambda$ = 2.3 × 10⁻⁶) and 24 TB drives, 3x
   replication ($\mu$ = 1/1.8 h) gives $\mu^2/(3\lambda^3)$ = 8 × 10¹⁵ h ≈ 10¹² years: ~12
   nines per stripe-year, RS(10,8) ~32. Then go to the fleet: $10^{13}$ objects × $10^{-11}$ = 100
   objects/year, and show that correlated events (AZ loss, firmware, operators, software bugs)
   dominate, which is why the code tolerates an AZ plus two failures.

   </details>

6. A disk returns wrong bytes without an error.
   <details><summary>Answer</summary>

   The per-shard CRC fails on read, so the front end treats the shard as missing and decodes from
   others; the end-to-end object checksum catches anything a CRC missed (or a decode bug) before
   bytes reach the client. Scrub finds the same errors proactively; repair rewrites the shard; a
   rising rate on one drive model triggers fleet action.

   </details>

7. How do you delete a bucket with a billion objects?
   <details><summary>Answer</summary>

   Not synchronously. Mark the bucket deleting (new writes fail), then a background job walks its
   key ranges partition by partition, writing tombstones at a throttled rate; extents lose live bytes
   and are compacted later; physical deletion waits for the grace period and the audit. Expose
   progress; let lifecycle expiry do the same work for users who just want data gone.

   </details>

8. How would you revoke a presigned URL?
   <details><summary>Answer</summary>

   You cannot revoke one URL: it is a signature over the request with an expiry. Revoke the
   credential that signed it (deactivate the access key or end the role session), add an explicit
   deny in the bucket policy for the key or the signer, or rotate the object's key. Hence short
   expiries and signing with short-lived credentials.

   </details>

9. What is the RPO of cross-region replication, and what about deletes?
   <details><summary>Answer</summary>

   RPO is the replication lag: whatever was committed in the source region but not yet copied when
   the region is lost. Measure the oldest unreplicated version; target p99 under 15 minutes. Delete
   markers replicate only if configured; permanent version deletes do not, so a mass deletion in the
   source does not propagate. For credential-compromise threats replicate into a different account
   with Object Lock.

   </details>

10. A temporary AZ outage starts. What happens to reads, and what do you shed?
    <details><summary>Answer</summary>

    Writes continue (Raft majority and data in two AZs; new extents placed 9/9 until the AZ
    returns, re-balanced later). Reads of shards in the lost AZ become degraded reads that decode
    from 10 shards, multiplying their I/O by ~10; with a third of HDD reads affected, demand can
    exceed the surviving IOPS. Pause scrub, GC compaction and lifecycle transitions, lower
    batch-class request budgets, and lean on the hot cache.

    </details>

11. Why does a 1 KB object cost more than its size suggests?
    <details><summary>Answer</summary>

    Its ~400 B of metadata is replicated 3x on NVMe at ~\$83/TB-month, while its data costs ~\$9 per
    TB of logical bytes on HDD: below ~11 KB the index costs more than the bytes, and each object
    also costs a Raft commit and an IOPS-bound read. Per-request fees and minimum billable sizes
    make pricing follow that cost; packing tiny objects is the engineering fix.

    </details>

12. The partition leader crashes after the Raft commit but before the witness bump. What breaks, and what does the new leader do?
    <details><summary>Answer</summary>

    The write is committed but its bucket's token never changed (or changed on only some replicas).
    If the new leader served it at once, a cache miss would return the new value while another front
    end's hit still matched the old token and returned the old one: new, then old. The new leader
    does not know which bumps finished, so before serving it advances the partition's witness epoch
    and waits out the old epoch's leases (consensus write + lease + drift, ~2.3 s, added after the ~1–2 s election).
    Every cached entry for the partition then misses once and refills through the leader.

    </details>

### Variants to practice

1. **Add a single-AZ, low-latency class for ML training and analytics: single-digit-millisecond
   reads, hundreds of thousands of requests per second per bucket (S3 Express One Zone-style).**

   <details><summary>What changes</summary>

   The decision that flips is "survive an AZ": data lives in one AZ, so the code becomes RS(10,4)
   (1.4x) or replication on NVMe, with no cross-AZ hops on reads or writes. Latency now comes from
   the metadata path, so the per-request signature check is replaced by session tokens obtained once
   per client, and the bucket's index is co-located in the same AZ as its data. The per-prefix
   budget of 6.1 disappears by pre-partitioning the bucket into many ranges at creation, and a
   hierarchical "directory bucket" namespace makes LIST cheaper. Durability drops to the AZ-loss
   probability, so the product must say so and steer users to copy results into the standard class
   ([`blob_storage`](../blob_storage/) section 5).

   </details>

2. **A data-lake customer wants directories with atomic rename: moving a folder of 10 million objects
   must be one operation.**

   <details><summary>What changes</summary>

   In a flat key space, rename is copy-and-delete of 10 million keys, minutes of work and never
   atomic. A hierarchical namespace stores an inode tree: each object's key resolves through
   directory entries (parent id, name), so rename updates one directory entry. The partition key
   becomes the parent directory id, which makes LIST of a directory a one-partition scan but turns
   path lookups into a walk of depth $d$ (cache the upper levels), and a rename across partitions
   becomes a two-partition transaction ([`consensus`](../consensus/) section 14). Hot directories
   become the new hot prefix. The data plane does not change at all: only metadata does.

   </details>

3. **Active-active buckets: writes accepted in two regions with read-after-write in each, and the
   bucket readable everywhere after a region loss.**

   <details><summary>What changes</summary>

   The per-region Raft log no longer orders all writes to a key, so concurrent PUTs in two regions
   need a conflict rule: last-writer-wins on a hybrid logical clock version
   ([`replication`](../replication/) section 9) keeps both versions in history but returns one as
   current, which must be documented because one write silently becomes non-current. Conditional
   writes (`If-Match`) cannot be honoured globally without a cross-region consensus round trip of
   tens of milliseconds, so either route conditional writes to a home region per key range or
   reject them. Replication becomes two-way with loop prevention (do not re-replicate a replicated
   version), and RPO stays the async lag.

   </details>

4. **An IoT customer stores 50 billion objects of ~1 KB each, written at 200k/s and mostly read once
   within a day.**

   <details><summary>What changes</summary>

   Section 11's crossover says metadata is ~11x the data cost here: 50 B × 1.2 KB is 60 TB of
   replicated NVMe index for 50 TB of payload, and 200k commits/s is 57 partitions at full budget.
   Options: inline tiny payloads into the metadata record (one write, no extent I/O, but NVMe priced
   bytes), or better, make the client batch: one object per device per minute holding many
   readings, which for devices reporting every second cuts objects and commits 60x and makes reads
   range GETs. Lifecycle expiry after
   a day keeps the index from growing, and since the data is short-lived it can stay in the
   replicated write buffer and never be erasure-coded ([`blob_storage`](../blob_storage/) section 12).

   </details>

## 15. Real-world references

- **Amazon S3 documentation and FAQs**: 11 nines of designed durability, storage across a minimum
  of three AZs for standard classes, request-rate guidance of 3,500 PUT/COPY/POST/DELETE and 5,500
  GET/HEAD requests per second per partitioned prefix, multipart limits, maximum object size raised
  to 50 TB (December 2025).
- **AWS News Blog, "Amazon S3 Update: Strong Read-After-Write Consistency"** (December 2020), and
  **Werner Vogels, "Diving Deep on S3 Consistency"** (All Things Distributed, April 2021): the
  metadata cache was the source of eventual consistency; a witness notified of every write acts as
  a read barrier; the team used proofs and model checking; S3 then held well over 100 trillion
  objects and served tens of millions of requests per second.
- **Bornholt et al., "Using Lightweight Formal Methods to Validate a Key-Value Storage Node in
  Amazon S3"** (SOSP 2021): ShardStore, a Rust key-value storage node with an LSM index and data
  stored outside the tree, crash consistency via soft-updates-style dependencies, validated by
  executable reference models, property-based testing and stateless model checking; 16 issues
  caught before production.
- **Andy Warfield, "Building and operating a pretty big storage system called S3"** (All Things
  Distributed, 2023, and USENIX FAST 2023 keynote): ~120 IOPS per drive regardless of capacity,
  heat management, erasure-coded shards spread over millions of drives, executable specifications.
- **AWS, "Summary of the Amazon S3 Service Disruption in the Northern Virginia (US-EAST-1) Region"**
  (March 2017): the mistyped capacity-removal command and the index and placement restarts.
- **Calder et al., "Windows Azure Storage: A Highly Available Cloud Storage Service with Strong
  Consistency"** (SOSP 2011) and **Huang et al., "Erasure Coding in Windows Azure Storage"** (USENIX
  ATC 2012): a partition layer over a stream layer of sealed, erasure-coded extents; LRC.
- **Beaver et al., "Finding a Needle in Haystack"** (OSDI 2010) and **Muralidhar et al., "f4:
  Facebook's Warm BLOB Storage System"** (OSDI 2014): packing small objects, RS(10,4) plus XOR across
  datacenters.
- **Ghemawat, Gobioff and Leung, "The Google File System"** (SOSP 2003) and **Weil et al., "Ceph"**
  (OSDI 2006) with **CRUSH** (SC 2006): a metadata master versus computed placement.
- **Cidon et al., "Copysets: Reducing the Frequency of Data Loss in Cloud Storage"** (USENIX ATC
  2013): placement and correlated failures.
- **Dropbox, "Inside the Magic Pocket"** (2016): an in-house exabyte block store replacing S3 for
  most of Dropbox's data, the build-vs-buy crossover.
- Related designs: [`11-file-sync.md`](11-file-sync.md) (content-addressed blocks on top of a blob
  store), [`34-lakehouse.md`](34-lakehouse.md) (conditional writes as commits),
  [`10-video-streaming.md`](10-video-streaming.md) and [`27-instagram.md`](27-instagram.md) (media
  on object storage), [`41-maps-navigation.md`](41-maps-navigation.md) (tile archives and map
  releases on object storage), and the S3 case study in
  [`../case_studies/architectures.md`](../case_studies/architectures.md).
