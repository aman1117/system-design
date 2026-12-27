# Design Dropbox/Google Drive file sync

> **Asked at:** Dropbox, Google (Drive), Microsoft (OneDrive), Apple (iCloud Drive), Box, Amazon · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`blob_storage`](../blob_storage/), [`databases`](../databases/), [`messaging`](../messaging/), [`networking`](../networking/), [`replication`](../replication/), [`caching`](../caching/), [`reliability`](../reliability/), [`architecture`](../architecture/)
> **Prerequisite reading:** [`blob_storage`](../blob_storage/) sections 7–9 (content-defined chunking, content addressing, the GC race), [`networking`](../networking/) sections 13–14 (long polling, connection servers), [`databases`](../databases/) section 10 (contention)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Most candidates draw "upload file to S3, save path in a DB" and stop. The interviewer is waiting
for three things: **delta sync** (upload only changed bytes), a **metadata journal** that gives
every device a total order of changes it can resume from, and **conflict handling** that never
loses a user's edit. Bytes are the cost problem; metadata is the correctness problem.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: sync vs storage, sharing, offline edits, file sizes, versioning | You see that sync semantics, not storage, is the product |
| 5–10 | Estimates: stored EB, upload Gbit/s with and without delta sync, commits/s, connected devices | Numbers that justify chunking and a notification tier |
| 10–15 | Block API + commit API + changes cursor; data model (namespaces, journal, blocks) | Idempotent, resumable, content-addressed |
| 15–25 | High-level design: block path, metadata path, notification path; edit-to-other-device sequence | Clean separation of bytes and metadata |
| 25–40 | Deep dives: chunking, journal and conflicts, notifications, block storage and GC, client engine | Correctness under concurrency, with numbers |
| 40–45 | Failures, security (dedup leaks, ransomware), cost, evolution | Principal signal: build vs buy storage at EB scale |

---

## 1. Clarify the problem

**Ask:** *Sync or just storage?* *Sharing?* (Shared folders change the partitioning.) *Real-time
co-editing?* (No: that is [`20-collaborative-editor.md`](20-collaborative-editor.md); here whole
files conflict.) *File sizes?* (Drives chunking.) *Version history?* (Drives retention cost.)

**Functional requirements**

1. Install a client on many devices; a folder stays in sync across them, including edits made
   offline.
2. Upload, download, rename, move, delete files and folders; files up to 50 GB.
3. Share a folder with other users (read or write); share links.
4. Version history (30 days) and restore deleted files.
5. Web and mobile access with previews (on-demand download).

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Durability | 11 nines for acknowledged files; never lose an edit, even in conflicts | The product's promise |
| Sync latency | p95 < 5 s (95 of 100 are faster) from commit to start of download on other online devices | Feels instant |
| Availability | 99.95% metadata API; block downloads 99.99% | Clients queue and retry offline |
| Consistency | Per-namespace total order of changes; linearizable commit per file | Devices converge; no lost updates |
| Bandwidth efficiency | Upload only changed blocks | Mobile, slow uplinks, cost |
| Client footprint | Low CPU/battery when idle | 100M+ devices |

**Out of scope:** real-time collaborative editing, full-text search, desktop OS integration
details, billing.

---

## 2. Back-of-the-envelope estimates

Assumptions: 500M registered users, 100M DAU, 10 GB stored on average per registered user,
2,000 files per user, each DAU edits 10 existing files (2 MB average) and adds 5 new files
(3 MB average, many of them photos) per day; each change reaches 2 other devices on average.

**Storage**

- Logical: 500M × 10 GB = **5 EB**. Dedup across versions plus compression saves an assumed 30%
  → 3.5 EB stored; with RS(10,4) (10 data + 4 repair pieces = 1.4x) → **4.9 EB raw**.
- Files: 500M × 2,000 = **10¹² file entries** × ~300 B ≈ **300 TB** of metadata (before replicas).

**Upload bandwidth (where delta sync matters)**

- Edited versions: 100M × 10 × 2 MB = 2 PB/day. With content-defined chunking assume ~15% of the
  bytes of an edited file are new (section 6.1 measures 93–99% reuse for small insertions when a
  file has ~100 chunks, which is why chunk size scales with file size there; real edits and
  compressed formats do worse) → **0.3 PB/day**.
- New files: 100M × 5 × 3 MB = **1.5 PB/day**.
- Total: 1.8 PB/day × 8 bits ÷ 86,400 s (one day) = **167 Gbit/s average**, ~500 Gbit/s at 3x peak.
- Without delta sync: 3.5 PB/day = 324 Gbit/s: delta sync nearly halves upload bandwidth and cuts
  edit-related storage growth 6.7x.
- Storage growth: 1.8 PB/day × 365 ≈ **660 PB/year** (~13%/year before deletes).

**Downloads, commits, notifications**

- Downloads to other devices: 1.8 PB × 2 = 3.6 PB/day ≈ **333 Gbit/s**.
- Commits: 100M × 15 = 1.5B/day ÷ 86,400 = **17k/s**, peak 3x ≈ **52k/s**.
- Notifications: 1.5B × 2 = 3B/day ≈ 35k/s, peak **~100k/s**.
- Connected devices at peak: 100M DAU × 2 devices × 50% online = **100M persistent connections**.
  At ~250k connections per server (memory and file descriptors, `networking/ws_fanout.hpp`
  `servers_needed`) = 400 servers plus two spares (N+2).
- Block index: count the blocks per file. By the rule of section 6.1 (block = file ÷ 16) a file of
  1–64 MiB has ~16 blocks whatever its size. If half of a user's 2,000 files are that large, that is
  ~16,000 blocks per user (the small files add a few thousand), 500M × 16,000 = 8 × 10¹² entries ×
  50 B ≈ **400 TB**, sharded. Do not divide the 3.5 EB by the block size a typical *byte* sits in
  (~1 MiB): one 4 MiB block and 32 blocks of 128 KiB are 33 entries, but 8 MiB ÷ their bytes-weighted
  average of 2 MiB says 4. Large blocks hold the bytes, small blocks fill the index.

**So what**

1. Storage dominates cost (EBs): dedup, compression, erasure coding and cold tiers are the levers,
   and at this size owning the storage layer is on the table.
2. Delta sync is worth ~160 Gbit/s and 1.7 PB/day of uploads: chunking is a first-class design choice.
3. Metadata is 10¹² rows with 52k ordered commits/s: shard it, and pick the shard key that keeps a
   sync unit's order on one shard.
4. 100M idle connections need a dedicated notification tier that carries signals, not data.

---

## 3. API design

Two planes: **blocks** (content-addressed bytes, immutable, idempotent by construction) and
**metadata** (ordered, transactional).

```http
POST /v1/namespaces/ns_4471/commit
Authorization: Bearer <device token>
Idempotency-Key: dev_9a:op_000812
{ "path": "/Plans/q3.xlsx", "parent_rev": "r_8812",
  "blocks": ["sha256:7c1e...", "sha256:a90f...", "sha256:31bb..."],
  "size": 2874112, "client_mtime": "2026-11-18T12:01:07Z", "device_id": "dev_9a" }
```

Responses:

```text
200 { "rev": "r_9031", "journal_id": 120455 }
412 { "error": "need_blocks", "need_blocks": ["sha256:a90f..."] }
409 { "error": "conflict", "current_rev": "r_9020",
      "saved_as": "/Plans/q3 (Aman's conflicted copy 2026-11-18).xlsx", "rev": "r_9032" }
```

- `PUT /v1/blocks/sha256:a90f...` with ≤ 16 MiB of (compressed) bytes → `201`. The server
  recomputes the hash and rejects mismatches. Re-uploading is a no-op.
- **Idempotency subtlety:** the client retries the commit after `412 need_blocks` with the *same*
  `Idempotency-Key` (it is the same logical operation). That only works if the server records the
  key's outcome **only for responses that changed state** (`200`, `409` with its conflicted copy);
  a `412` changed nothing and must not be cached, or every retry would replay the `412` forever
  (contrast Stripe-style keys, which also store errors once execution started:
  [`api_design`](../api_design/) section 3).
- **`need_blocks` is scoped to the caller.** A hash counts as present only if the block is
  already referenced by a namespace this user can read (or was uploaded by this device in the
  commit window); otherwise the server asks for the bytes even if another user stored them.
  Answering "present" for anyone's block would turn the hash into a capability (section 6.4).
- `GET /v1/namespaces/ns_4471/changes?cursor=120380&limit=1000` →
  `{ "entries": [{ "journal_id": 120455, "op": "upsert", "path": "/Plans/q3.xlsx", "rev": "r_9031",
  "blocks": [...], "size": 2874112 }], "cursor": 120455, "has_more": false }`.
  The cursor is the last journal ID applied: resumable after any crash, keyset pagination
  ([`api_design`](../api_design/) `pagination.hpp`).
- `GET /v1/notify?cursors=ns_4471:120455,ns_88:9001&timeout=90` (long poll) →
  `{ "changed": ["ns_4471"] }` or `{ "changed": [], "backoff_s": 30 }`. It never returns data.
- `GET /v1/blocks/{hash}` → bytes (presigned, cacheable forever).
- `POST /v1/shares { "path": "/Plans", "members": [{"user":"u_77","role":"editor"}] }` →
  converts the folder into its own namespace and mounts it for each member.

**Rate limits and errors:** per-device token buckets on commits and block uploads (a buggy client
in a loop must not take down a shard, [`reliability`](../reliability/)); `429` with
`Retry-After`; `507` over quota. Dropbox's public API exposes the same shape:
`list_folder/continue` with a cursor plus a `list_folder/longpoll` endpoint.

---

## 4. Data model and storage choice

**The key abstraction is the namespace**: a user's root folder is one namespace; each shared
folder is another, *mounted* into each member's tree. Every change in a namespace gets the next
`journal_id`. A device's sync state is just one cursor per namespace it can see.

```sql
CREATE TABLE namespaces (
  ns_id BIGINT PRIMARY KEY, kind ENUM('root','shared'), owner_id BIGINT,
  next_journal_id BIGINT NOT NULL            -- incremented inside every commit transaction
);
CREATE TABLE journal (                       -- append-only, per-namespace total order
  ns_id BIGINT, journal_id BIGINT,
  op ENUM('upsert','delete','move'), path VARCHAR(4096), path_norm VARCHAR(4096),
  file_id BIGINT, rev VARCHAR(16), blocklist_hash BINARY(32), size BIGINT,
  device_id VARCHAR(32), author_id BIGINT, committed_at TIMESTAMP,
  PRIMARY KEY (ns_id, journal_id)
);
CREATE TABLE files_latest (                  -- current state, for conflicts and listing
  ns_id BIGINT, path_norm VARCHAR(4096),     -- NFC-normalized, case-folded
  file_id BIGINT, rev VARCHAR(16), journal_id BIGINT, blocklist_hash BINARY(32),
  size BIGINT, is_dir BOOLEAN, deleted BOOLEAN,
  PRIMARY KEY (ns_id, path_norm)
);
CREATE TABLE mounts (user_id BIGINT, ns_id BIGINT, mount_path VARCHAR(4096), role VARCHAR(8),
  PRIMARY KEY (user_id, ns_id));
```

```text
blocklists  key blocklist_hash -> ordered [block hashes]           (KV, content-addressed)
blocks      key block_hash     -> cell, volume, size, refcount, last_touched   (sharded by hash)
versions    key file_id#rev    -> blocklist_hash, size, created_at (expire after 30 days)
ns_blocks   key ns_id#block_hash -> ref count in this namespace     (reverse index, in the ns shard)
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Commit (check parent rev, append journal, update latest) | 52k/s | `ns_id` (one shard, one txn) | Sharded SQL |
| List changes since cursor | ~100k/s | `(ns_id, journal_id > c)` range | Sharded SQL / replicas |
| Which blocks are missing (for this user) | ~150k hashes/s | `(ns_id, block_hash)` | `ns_blocks` reverse index in the namespace's shard (section 6.4) |
| Read/write block bytes | ~1 Gbit/s × hundreds | `block_hash` | Block store |
| Resolve a user's namespaces | per connect | `user_id` | `mounts` |
| Version history / restore | low | `file_id#rev` | KV |

**Why shard by `ns_id`, not `user_id`?** A commit must atomically check `parent_rev`, take the
next `journal_id` and update `files_latest`: one shard, one local transaction. A shared folder
written by 200 users still lives on one shard. Sharding by user would turn every shared-folder
write into a cross-shard transaction. The cost: a giant team namespace is a hot shard (deep dive
6.2). Dropbox has described Edgestore, its metadata store built on sharded MySQL.

---

## 5. High-level design

```mermaid
flowchart LR
    Client["Sync client<br/>watcher, hasher, local DB"] -->|"commit, changes"| MetaAPI["Metadata API<br/>stateless"]
    Client -->|"blocks"| BlockAPI["Block API<br/>stateless"]
    MetaAPI --> MetaDB["Metadata store<br/>sharded by ns_id"]
    MetaAPI --> BIdx["Block index<br/>sharded by hash"]
    BlockAPI --> BIdx
    BlockAPI --> Store["Block store<br/>RS-coded cells"]
    MetaDB -->|"CDC of journal"| Log["Change log<br/>keyed by ns_id"]
    Log --> Fanout["Notification fan-out<br/>ns to devices"]
    Fanout --> Conn["Connection servers<br/>100M long polls"]
    Conn -->|"ns changed"| Client
    Log --> Workers["Async workers<br/>previews, search, quotas"]
    Workers --> Store
    GC["Block GC<br/>refcount plus audit"] --> BIdx
    GC --> Store
    Web["Web and mobile"] --> MetaAPI
```

- **Client** watches the file system, chunks and hashes changed files, keeps a local SQLite of the
  last synced state and one cursor per namespace.
- **Block API** checks hashes against the index and stores bytes in an erasure-coded block store
  (the `ChunkStore` of [`blob_storage`](../blob_storage/) `object_store.hpp`: SHA-256 keys, RS
  shards, CRC per shard, scrub, refcounts, grace-period GC).
- **Metadata API** runs the commit transaction on the namespace's shard.
- **Change log**: CDC from the journal tables ([`messaging`](../messaging/) section 12) keyed by
  `ns_id`, so per-namespace order is preserved; no dual write.
- **Fan-out** maps `ns_id` → subscribed devices → connection servers, and sends "namespace changed".
- **Async workers** build previews and thumbnails, index for search, update quotas.

**Critical path: edit on laptop → appears on phone**

```mermaid
sequenceDiagram
    participant L as Laptop client
    participant M as Metadata API
    participant B as Block API
    participant D as Metadata shard
    participant N as Notifier
    participant P as Phone client
    L->>L: file changed, CDC-chunk, SHA-256 each block
    L->>M: commit path, parent_rev r_8812, block list
    M->>B: which of these hashes exist
    B-->>M: one missing
    M-->>L: 412 need_blocks
    L->>B: PUT missing block, compressed
    B-->>L: 201
    L->>M: commit again, same Idempotency-Key
    M->>D: txn: check latest rev is r_8812, journal_id 120455, update latest
    D-->>M: committed
    M-->>L: rev r_9031
    D-->>N: CDC event ns_4471 at 120455
    N-->>P: long poll returns ns_4471 changed
    P->>M: changes since cursor 120380
    M-->>P: entry r_9031 with block list
    P->>B: GET blocks it does not have locally
    P->>P: write temp file, fsync, atomic rename, cursor 120455
```

Latency: hashing a 2 MB file < 50 ms; 2 RTTs of commit; one block PUT; CDC + fan-out ~100–500 ms;
the phone's list + block GET ~2 RTTs plus transfer. Well under the 5 s p95 target when both are
online. Clients may start downloading blocks before the commit finishes ("streaming sync") to
overlap the two transfers for large files.

---

## 6. Deep dives

### 6.1 Chunking and delta sync

From [`blob_storage`](../blob_storage/) section 7 (`chunking.hpp`): after a 16-byte insertion in
the middle of a 1 MiB file, fixed-size chunking keeps 50.0% of the bytes (every chunk after the
insertion shifts), while content-defined chunking keeps ≥ 98.8% (one new chunk). After 8
insertions into 512 KiB: fixed 12.2%, FastCDC 93.0%.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Whole file | Re-upload on every change | Trivial | 50 MB re-upload for a 1-byte edit | Small files only |
| Fixed-size blocks (e.g. 4 MiB) | Hash each block | Simple, fast, good for in-place overwrites | An insertion shifts all later blocks | DB files, VM images, appends |
| rsync-style rolling diff | Receiver sends block signatures, sender finds matches at any offset | Minimal transfer | Needs the old file on both sides; server stores files, not blocks; CPU | Point-to-point copies |
| Content-defined chunking (FastCDC) | Cut where a rolling hash of the last bytes matches a pattern, e.g. 17 chosen bits all zero: chance $2^{-17}$ per byte, so blocks average $2^{17}$ B = 128 KiB; blocks content-addressed | Insertions change ~1 block; dedup across versions and files | Variable sizes; index entry per block | Default for sync and backup |

**Choice:** FastCDC with the average chunk size **scaled to the file**: ~size ÷ 16, clamped to [64
KiB, 4 MiB], with min = average ÷ 4 and max = 4 × average (so up to **16 MiB**); files under 64 KiB
are one block. Each block compressed (Brotli/zstd) before upload. Why scale? `chunking.hpp`'s 93–99%
reuse holds when a file has ~100 chunks. A fixed ~1 MiB average would give a 2 MB spreadsheet two
chunks, so any edit re-uploads ~50% of it and the 15% assumption of section 2 breaks; at 2 MB ÷ 16 =
128 KiB, one localized edit replaces one chunk (~170 KiB ≈ 8% of the file: a random byte lies more
often in a long chunk, so the chunk you hit is longer than the average one). Why not tiny chunks
everywhere: index size and per-block overhead. Per PB, 8 KiB blocks need ~1.2 × 10¹¹ index entries
(~6 TB); 1 MiB blocks, ~10⁹ (~48 GB); our 3.5 EB needs ~400 TB of index with sizes scaled to the
file, ~21 PB at 8 KiB. Large files (where the bytes are) get 4 MiB average blocks, and the max must
stay 4x the average: capping it at 4 MiB too would make nearly every cut a forced max-size cut, i.e.
fixed-size blocks, and one insertion would shift every later block again (below its average size
FastCDC cuts with chance $2^{-24}$ per byte here, so only $1 - e^{-3/16} = 0.17$ of the blocks would
end on their own between 1 and 4 MiB). A 1-byte change in a 1 GB file uploads one chunk, ~4 MiB on
average (the chunk hit by an edit is size-biased toward larger ones, at most 16 MiB), fine on any
modern link. **Don't** chunk already-encrypted or per-file-compressed formats expecting dedup: a
small edit rewrites everything after it (zip-based office files still benefit partly; media files do
not).

**What Dropbox actually does** is a useful counterpoint: fixed 4 MiB blocks (its public API's
`content_hash` is SHA-256 over 4 MiB blocks), and measurement studies (Drago et al., section 15)
report delta encoding and compression on top to cut the bytes on the wire. Fixed blocks plus deltas saves *bandwidth*
on small edits as well as CDC, but not *storage* (each new version stores whole new blocks unless
you also store deltas); CDC saves both at the cost of a larger index. Either is defensible: say
which cost you are optimizing.

### 6.2 The journal, ordering and conflicts

**Why a per-namespace journal?** A device must answer "what changed since I last synced?" after
being offline for a week, in a crash-safe, resumable way. A monotonic `journal_id` per namespace
makes the answer a range scan and the device's state a single integer. Timestamps cannot do this
(clock skew, ties; [`replication`](../replication/) `clocks.hpp`).

**Concurrent edits.** Two devices edit `q3.xlsx` offline, both from `r_8812`. The first commit wins
(its `parent_rev` matches). The second fails the check: what now?

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Last writer wins | Overwrite by timestamp or arrival | Simple | Silently loses an edit | Never for user files |
| Conflicted copy | Keep both: loser saved as "q3 (X's conflicted copy).xlsx" | Never loses data; user decides | User must merge by hand | **Opaque files (default)** |
| Version vectors + siblings | Detect concurrency, keep siblings | Precise | Users do not understand siblings | Internal KV stores |
| Merge (OT/CRDT) | Merge edits semantically | Best UX | Needs to understand the format | Docs/sheets editors only |

**Choice:** optimistic concurrency on `parent_rev` (compare-and-set, as in
[`api_design`](../api_design/) `etag.hpp`) plus conflicted copies; both versions also live in
version history. Deletes are soft (tombstone journal entries), so a delete racing an edit
resolves to "keep the edit".

**Moves and names.** Moves are journal entries with `file_id`, so a rename does not re-upload.
Paths are compared after Unicode NFC normalization and case folding (macOS and Windows file
systems are case-insensitive): two devices creating `Report.pdf` and `report.pdf` is a conflict,
not two files. A folder move of 100k files: with path-keyed rows it is 100k journal entries
(chunked into transactions); a parent-pointer model makes it one row but makes path lookups a
traversal. Path-keyed with batched moves is simpler and keeps `changes` streaming trivial.

**Hot namespaces.** A 50k-member company folder commits only
$50{,}000 \times 15 / 86{,}400 \times 3 \approx 26$/s at peak, easy for one shard; the load is the
**fan-out**: each commit is a hint to ~100k devices, ~2.6M hints/s, and each hint triggers a
`changes` read. Mitigate: coalesce hints to at most one per device per second (≤ 100k/s), batch
commits (`commit_batch` of many files in one transaction), split very large shared folders into
sub-namespaces, serve `changes` from replicas (followers lag by ms; the cursor makes stale reads
safe: the client just sees fewer entries and asks again).

### 6.3 Notifications to 100M connected devices

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Polling every 30 s | Ask `changes` periodically | Stateless | 100M ÷ 30 = 3.3M req/s, 99% empty (2,880 polls a day for ~15 changes); ≤ 30 s latency | Never at this scale |
| Long poll (90 s) | Server holds request until change or timeout | Plain HTTP, proxies OK, idempotent | 100M ÷ 90 = 1.1M re-polls/s | Simple, robust default |
| WebSocket | Persistent duplex connection, server pushes | Lowest latency; only heartbeats when idle | Stateful tier, reconnect storms | Desktop clients at scale |
| Mobile push (APNs/FCM) | OS vendor delivers a wake-up | Works when app is closed | Best effort, rate limited | Mobile background |

**Choice:** persistent connections (WebSocket, long poll as fallback) for desktop, OS push for
mobile, and the invariant **notifications are hints, the journal is the truth**. A lost
notification only delays sync until the next poll or reconnect, because the client always asks
`changes` from its cursor. That makes the fan-out tier best-effort and stateless (subscriptions
are rebuilt on reconnect), the design from [`networking`](../networking/) section 14.

Fan-out math: 52k commits/s × ~2 subscribed devices ≈ 100k pushes/s across 400 connection
servers ≈ 250/s each: trivial. The danger is **reconnect storms**: a connection-server deploy or
crash drops 250k clients who all reconnect at once. Use jittered reconnect backoff and
drain-before-restart (`ws_fanout.hpp` `reconnect_storm` shows lockstep vs jittered), and coalesce
50 changes to one namespace in a second into one hint per device.

### 6.4 Block storage, dedup scope and garbage collection

**Dedup scope is a security decision** ([`blob_storage`](../blob_storage/) section 8):

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| No dedup | Store every upload | Simplest, no side channels | Pays for every copy | Small systems, E2E-encrypted data |
| Per-user client-side | "Skip upload" only if the hash is in the user's own namespaces | Saves bandwidth for re-saves, copies, moves | Misses cross-user duplicates | **Default for the client protocol** |
| Global client-side | Skip upload if *anyone* stored the hash | Max bandwidth saving | Leaks file existence; knowing a hash = getting the file | Never without proof of ownership |
| Global server-side | Client always uploads; storage layer dedups by hash | Storage saving, invisible to clients | Upload bandwidth not saved | **Default for storage** |

**Choice:** per-user client-side plus global server-side dedup (or cross-user client hits only
after a proof of ownership: answering challenges about the bytes). This is not hypothetical:
Mulazzani et al. (USENIX Security 2011) showed that Dropbox's client protocol of the time linked
a chunk to any account that presented its SHA-256, so knowing a file's hashes was enough to
download it from someone else's storage; Dropbox changed the protocol after disclosure. The
scoped check needs a per-namespace view of block references (sized below); the storage layer
still stores one copy.

**The structure behind "is this hash in the user's own namespaces?"** Blocklists map files to
blocks; the check needs the reverse. Keep a **reverse index** `ns_blocks`, keyed
`(ns_id, block_hash)`, in each namespace's metadata shard, inserted by the commit transaction and
removed by GC: with ~1 referencing namespace per stored block it is ~8 × 10¹² entries × ~40 B ≈
**320 TB** before replicas (the size of the block index), and a user's check is a batched point
lookup in each of their (usually 1–3) namespaces on shards the commit touches anyway. In front of
it, optional per-namespace **Bloom filters** (1% false positives cost $-\ln 0.01/(\ln 2)^2 = 9.6$
bits per block: ~16,000 blocks per user × 9.6 bits ≈ 19 KB, ~10 TB in total,
[`probabilistic`](../probabilistic/)) answer the common "not present" without a lookup; a "maybe" is
always confirmed in the index, because a false "already have it" would lose the block.

- **Garbage collection race.** A block is unreferenced (refcount 0) just as a new commit wants to
  reuse it. `object_store.hpp` reproduces it and fixes it with a grace period: GC deletes only blocks
  unreferenced *and* untouched for longer than the longest commit window, and commit re-checks
  existence. Run a periodic mark-and-sweep audit against refcounts; soft-delete before reclaiming;
  rate-limit and alarm GC (a GC bug destroys data every replica agrees on).
- **Retention, durability, encryption.** Old blocklists are kept 30 days; RS(10,4) within a region
  plus a second region; end-to-end checksums from client hash to disk; per-block keys wrapped by
  per-account keys allow crypto-shredding while still deduplicating within a user.

### 6.5 The client is half the system

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Compare local vs remote by mtime | Newer timestamp wins | Trivial | Clock skew, cannot tell "deleted here" from "created there" | Never |
| Event replay | Apply local FS events and remote journal entries as they arrive | Low CPU | Lost or reordered OS events corrupt state; hard to recover | Hints only |
| Three trees with a merge base | Compare **remote**, **local** and **synced** (last agreed state) | Every case decidable by comparing each side with **synced**: neither changed → nothing; only local → upload; only remote → download; both → conflict | More state on the client | **Default** |

**Choice:** three trees, the model Dropbox described when it rewrote its sync engine (Nucleus, in
Rust, 2020); file-system events and notifications only tell the engine where to look.

Crash safety: download to a temp file, fsync, atomic rename, then advance the cursor (cursor last,
so a crash replays rather than skips). Throttle hashing and uploads on battery. Test with
deterministic simulation and randomized fault injection (Dropbox's CanopyCheck and Trinity
testing frameworks are public descriptions of this). The server must survive buggy clients from
years ago: version-gate the protocol, rate limit per device, and keep a remote kill switch.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x users | Metadata shards, block index, connections | More shards (move namespaces between shards online with CDC + cutover, [`architecture`](../architecture/) `migration.hpp`), more connection servers |
| Large enterprises | Hot namespaces, 1M-file folders, admin audit | Sub-namespaces, batched commits, team-level spaces, audit log off the CDC stream |
| 10x storage | Storage bill | Cold tier for files untouched > 90 days (most are), LRC instead of RS for cheaper repair, denser disks |
| Mobile-first | Phones cannot hold full trees | Placeholders (on-demand files), thumbnails, selective sync |

**Multi-region.** A namespace has one home region (where its shard's leader lives): commits are
local there, single-leader, no cross-region conflicts. Other regions serve `changes` from replicas
and blocks from regional caches. Blocks are replicated to a second region asynchronously (RPO of
minutes for new blocks); the commit is acknowledged after the block is durable in the home region.
Data residency: pin namespaces of EU tenants to EU regions; the namespace is the unit of placement.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Metadata shard leader dies | Replication health | Semi-sync replica promoted; commits retried with same idempotency key | Seconds of commit errors; clients retry |
| Block store node/disk loss | Heartbeats, scrub | RS reconstruct from any 10 of 14 (10 unknown pieces need 10 independent equations, each surviving piece is one); repair in background | None |
| Commit acknowledged, block missing (bug or GC race) | Commit-time existence check, audits | Grace-period GC; reject commits that reference absent blocks | Retry upload |
| Connection server crash | Connection count drop | Jittered reconnect; hints are optional | Sync delayed seconds |
| Notifier / change log lag | Consumer lag | Clients fall back to polling `changes` every few minutes | Slower sync |
| Buggy client release deletes files | Spike in delete rate per client version | Kill switch by version; restore from journal and version history | Bulk restore |
| Ransomware encrypts a user's files | Spike of rewrites that turn low-entropy files into high-entropy ones (encrypted bytes look random, ~8 bits of information per byte). High entropy alone proves nothing: zip, docx and photos are at ~8 bits too | Alert user; one-click "restore namespace to time T" from the journal | Recoverable |
| Region outage | Health checks | Namespaces fail over to replica region (RPO seconds to minutes) | Brief read-only |

---

## 9. Security, privacy and abuse

- **Auth:** per-device OAuth tokens, revocable from the account page; share links are capability
  URLs with optional password, expiry and download limits.
- **Encryption:** TLS in transit; envelope encryption at rest; optional end-to-end encryption for
  some folders, which disables server-side previews, search and cross-user dedup.
- **Dedup side channels** and **proof of ownership**: section 6.4.
- **Abuse:** malware or illegal content via public links: scan shared files, hash-match known
  illegal content, rate-limit link downloads (a viral public link must not become a free CDN).
- **Insider access and deletion:** audited just-in-time access to user data; account deletion
  removes metadata and crypto-shreds per-account keys.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Commit success rate (non-conflict) | 99.95% over 30 days |
| Sync latency: commit → other device has file (both online) | p95 < 5 s, p99 < 30 s |
| Block upload/download success | 99.99% |
| Durability: blocks failing end-to-end checksum on read | 0 unrecoverable |
| Notification delivery lag | p99 < 2 s |

Dashboards: commits and conflicts per shard (hot namespaces), replica lag, `need_blocks` ratio
(dedup working), repair backlog, GC deletions/day (alarm on spikes), reconnect rate, errors by
client version. Client telemetry is essential: "stuck syncing" is invisible server-side. Alert on
SLO burn rate (errors now ÷ errors the SLO allows, [`observability`](../observability/) `slo.hpp`).

---

## 11. Cost

Approximate monthly, prices labelled as assumptions:

| Item | Arithmetic | Monthly |
|---|---|---|
| Storage on S3 Standard (list \$0.023/GB) | 3.5 EB = 3.5 × 10⁹ GB × \$0.023 | ≈ \$80M |
| Tiered cloud: 30% Standard, 70% Glacier IR (\$0.004) | 3.5 × 10⁹ × (0.3 × 0.023 + 0.7 × 0.004) | ≈ \$34M + retrieval fees |
| Own storage at an assumed \$5/raw TB-month | 4.9 EB = 4.9M TB × \$5 | ≈ \$25M |
| Download egress at an assumed \$0.02/GB | 3.6 PB/day × 30 = 1.08 × 10⁸ GB × \$0.02 | ≈ \$2M |
| Metadata (300 TB files + 400 TB block index + 320 TB `ns_blocks`, 3 replicas, SSD) | ~3 PB SSD ≈ 1,100 DB servers × \$1,000 | ≈ \$1.1M |
| Connection servers | 400 × \$500 | ≈ \$0.2M |

Storage is ~88% of the bill, even on owned hardware. The levers, in order: (1) **cold tiering** of
files untouched for months (most are), (2) **erasure coding** instead of replication on owned
hardware (1.4x vs 3x raw), (3) **dedup and compression**, (4) **version retention** policy (30 days
of edit history is ~0.3 PB/day × 30 = 9 PB of old blocks). The build-vs-buy crossover is why Dropbox
moved most of its data from S3 to its own Magic Pocket system around 2015–2016.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Upload/download files, store in blob store | Defines sync semantics: ordering, offline, conflicts, versions | Separates the problem into bytes (cost), metadata (correctness), notifications (scale) and the client (half the system) |
| Data & storage | Files table keyed by path | Namespaces, per-namespace journal and cursors, content-addressed blocks | Shard key = sync unit (namespace) so commits are single-shard; dedup scope chosen for security |
| Scaling | Bigger DB, CDN | CDC chunking with numbers, long-poll/WebSocket tier, sharded block index | Hot shared namespaces, online namespace moves, reconnect storm control |
| Failure handling | Retries | Idempotent commits, conflicted copies, grace-period GC | "Never lose an edit" as the invariant: soft deletes, journal-based restore, kill switches for client versions |
| Cost / operability | Mentions S3 cost | Computes storage \$ per month, tiering | Build-vs-buy crossover at EB scale; GC as the most dangerous job; client telemetry |
| Evolution | Adds features as asked | Selective sync, previews | Protocol versioning for clients in the field for years; migration of metadata and storage without downtime |

**Principal-only insights**

- **The sync unit is the shard key.** Namespaces give a total order per sync unit, single-shard
  commits, a one-integer device state and a unit of placement for residency. Choosing user_id
  makes sharing a distributed transaction forever; this is a one-way door.
- **Notifications are hints; the journal is the truth.** That single invariant makes the 100M
  connection tier stateless and lossy-safe, and makes every client recovery path the same code.
- **The most dangerous code is the code that deletes.** GC, version expiry and client-side delete
  propagation cause the incidents that end companies. Soft delete, grace periods, independent
  audits, rate limits on deletions and per-client-version kill switches.
- **Dedup is a product and security decision, not just an optimization.** Cross-user client-side
  dedup leaks existence and enables hash-based file theft; scope it.
- **At EB scale storage is the company's gross margin.** The arithmetic (\$80M vs \$25M per month)
  justifies a storage team; below a few tens of PB it does not. Say where the crossover is: cloud
  storage costs \$23 per TB-month, owned 1.4 × \$5 = \$7, so an assumed \$1M-a-month team pays for
  itself above ~60 PB.

---

## 13. Common mistakes and red flags

- Re-uploading whole files on every change; no chunking discussion.
- Using timestamps (mtime) to order changes or resolve conflicts (last writer wins loses edits).
- Polling for changes from 100M devices.
- Sharding metadata by user while supporting shared folders, without noticing the cross-shard writes.
- Global client-side dedup without considering the side channel.
- Hard deletes and eager GC; no version history.
- Notification messages that carry data, so a lost notification loses a change.
- Ignoring case-insensitive file systems and Unicode normalization.

---

## 14. Follow-up questions

1. A user moves a folder containing 100k files. What happens?
   <details><summary>Answer</summary>

   With path-keyed rows it is 100k `move` journal entries, committed in batches of a few thousand
   per transaction; other devices apply them as renames (no re-download, `file_id` unchanged).
   A parent-pointer model would make it one row but every path lookup a traversal and every
   `changes` consumer would need to resolve paths. Batching keeps the simple model fast enough.

   </details>

2. How does LAN sync work and why bother?
   <details><summary>Answer</summary>

   Devices on the same network discover each other (broadcast/mDNS) and fetch blocks by hash
   from a peer before the internet; hashes make peer data verifiable, and the server still
   authorizes which blocks a device may request. It saves WAN bandwidth in offices where 50
   laptops sync the same shared folder.

   </details>

3. Ransomware encrypts all files on a laptop and they sync. How do you help?
   <details><summary>Answer</summary>

   Every rewrite is a new version; old blocklists remain for the retention period. Detect mass
   rewrites (rate, entropy of new blocks, extensions) and alert. Restore is "replay the
   namespace journal to time T": for each file, pick the latest rev before T. Make it one click.

   </details>

4. How would you add end-to-end encryption?
   <details><summary>Answer</summary>

   Encrypt blocks client-side with per-folder keys shared to members' device keys. You lose
   server-side previews, search, malware scanning and cross-user dedup; chunk before encrypting
   so delta sync still works. Convergent encryption (key = hash of content) restores dedup but
   reintroduces the "does this file exist" leak. Key recovery and device enrollment are the hard
   product problems.

   </details>

5. Why not just use rsync?
   <details><summary>Answer</summary>

   rsync computes a diff between two specific copies of a file at transfer time; it needs the old
   version on the receiver and produces no reusable artifact. Content-addressed CDC blocks give
   delta transfer *and* dedup across versions, files and devices, verifiable integrity, and
   immutable cacheable objects. rsync-style binary deltas can still be used inside a changed block.

   </details>

6. Two devices with skewed clocks edit the same file. Who wins?
   <details><summary>Answer</summary>

   Nobody "wins" by clock: the server orders commits by `journal_id` and checks `parent_rev`. The
   first commit to arrive succeeds; the second becomes a conflicted copy. `mtime` is stored as
   metadata for display only.

   </details>

7. How do you enforce quotas with dedup?
   <details><summary>Answer</summary>

   Charge logical bytes (file sizes in the user's namespaces), not physical: users should not
   benefit or suffer from other people's data. Shared folders count against the owner (or each
   member, a product decision). Quota updates are asynchronous from the change log with a small
   overdraft tolerance; the commit path checks a cached quota.

   </details>

8. How do you test a sync engine?
   <details><summary>Answer</summary>

   Deterministic simulation: model client, server and file system, inject crashes, reordering and
   concurrent edits with a seeded scheduler, and check invariants (all devices converge; no
   acknowledged data lost; no file resurrected after delete). Dropbox published CanopyCheck and
   Trinity as examples; this repo's checks follow the same pattern.

   </details>

9. A 50 GB file upload over a flaky connection?
   <details><summary>Answer</summary>

   It is ~12,000 blocks averaging 4 MiB (the clamp of section 6.1; at most 16 MiB) uploaded independently and in
   parallel; each is idempotent by hash, so after a disconnect the client asks which hashes are
   missing and continues. The commit references the blocklist only at the end. Throttle on
   metered networks.

   </details>

### Variants to practice

1. **A company puts its whole drive in one shared namespace: 200,000 members, 50 M files, with
   per-folder permissions inside it.**

   <details><summary>What changes</summary>

   The namespace is today the unit of order, placement and permission (section 4); per-folder ACLs
   inside it mean the `changes` feed must filter every journal entry by what the reading user may
   see. Store permissions as relation tuples checked Zanzibar-style ([`security`](../security/)
   sections 8–9), batch the check per page of journal entries, and carry a consistency token so a
   member removed from a folder never receives an entry committed after the removal (the new-enemy
   problem). The commit rate is fine, 200,000 x 15 a day is ~100/s at peak on one shard, but 50 M
   files make first sync, listing and folder moves the bottlenecks, so new devices need selective
   sync and placeholders. Splitting the drive into sub-namespaces per top-level folder keeps
   journals and permission checks small, at the price of moves between them becoming cross-namespace
   copies.

   </details>

2. **Version history must be kept forever, with legal hold, instead of 30 days.**

   <details><summary>What changes</summary>

   The GC of section 6.4 no longer reclaims old versions: edited versions add ~0.3 PB/day of new
   blocks (section 2), ~110 PB a year that 30-day retention used to free, so content-defined
   chunking's cross-version dedup and cold tiers stop being optimisations and become the storage
   plan ([`blob_storage`](../blob_storage/) section 13). Refcounts must cover every retained
   blocklist, and the mark-and-sweep audit becomes slower and more critical, since a GC bug now
   destroys data the user was promised forever. Deletion collides with holds: crypto-shredding a
   per-account key (section 6.4) erases everything at once, exactly what a hold forbids, so holds
   are checked before any key is destroyed. Versions also become a product surface (restore a folder
   to a date), which needs a per-namespace index by time over the journal.

   </details>

3. **Developers sync repositories and build trees: 10 M small files per user, and one device produces
   10,000 file changes per second during a build.**

   <details><summary>What changes</summary>

   One commit transaction per file (section 3) lets a single device saturate its namespace shard and
   its rate limit, so the protocol flips to batched commits of many files per transaction, and the
   client coalesces changes for a second or two before committing. Files under 64 KiB are one block
   each (6.1), so 10 M of them are 10 M block-index entries and 10 M tiny objects: pack small blocks
   into large storage files with an offset index, the small-file problem of
   [`blob_storage`](../blob_storage/) section 12. Metadata at 300 B per entry is 3 GB for such a
   user against 600 KB for the average user of section 2, so these users dominate shard sizing. The
   client hits limits first: walking and hashing 10 M files, OS watcher limits and the three-tree
   comparison of 6.5 need incremental indexes, and ignore rules for build outputs save more than any
   server change.

   </details>

4. **A shared namespace has members in the EU and the US, EU data residency applies to its contents,
   and both sides want commits to feel local.**

   <details><summary>What changes</summary>

   Section 7 gives each namespace one home region; the tempting fix, a leader in each region, would
   end the total order of the journal and turn edits made within one RTT of each other into
   conflicted copies. The better answer keeps the single leader in the EU (residency decides the
   home) and observes that commits do not need local latency: the client already queues changes and
   the target is 5 s p95, so a 70–150 ms commit RTT for US members is invisible. Blocks stay in EU
   storage and US members read them across the ocean, or through a non-persistent edge cache if the
   residency policy allows it, a legal question to raise rather than assume
   ([`architecture`](../architecture/) section 11). The namespace stays the unit of placement, so
   moving a team between jurisdictions is a namespace migration with a CDC cutover.

   </details>

---

## 15. Real-world references

- **Dropbox Magic Pocket**: Dropbox Tech Blog, *Inside the Magic Pocket* and *Scaling to exabytes
  and beyond* (2016): an in-house, content-addressed, erasure-coded block store that replaced S3
  for most of Dropbox's data (see the case study in [`blob_storage`](../blob_storage/)).
- **Dropbox sync engine**: *Rewriting the heart of our sync engine* (2020, Nucleus in Rust; the
  remote/local/synced trees) and *Testing sync at Dropbox* (2020, CanopyCheck and Trinity),
  Dropbox Tech Blog.
- **Dropbox metadata**: *(Re)Introducing Edgestore* (2016), Dropbox Tech Blog: a metadata store on
  sharded MySQL.
- **Dropbox compression**: *Broccoli: Syncing faster by syncing less* (2020), Dropbox Tech Blog.
- **Measurement**: Drago et al., *Inside Dropbox: Understanding Personal Cloud Storage Services*,
  IMC 2012 (traffic analysis of the client protocol, chunking and bundling).
- **Content-defined chunking**: Muthitacharoen, Chen and Mazières, *A Low-bandwidth Network File
  System*, SOSP 2001 (LBFS); Xia et al., *FastCDC*, USENIX ATC 2016.
- **rsync**: Tridgell and Mackerras, *The rsync algorithm*, ANU technical report, 1996.
- **Dedup side channels**: Harnik, Pinkas and Shulman-Peleg, *Side channels in cloud services:
  deduplication in cloud storage*, IEEE Security & Privacy, 2010; Mulazzani et al., *Dark Clouds
  on the Horizon: Using Cloud Storage as Attack Vector and Online Slack Space*, USENIX Security
  2011 (hash-based retrieval against Dropbox); Halevi et al., *Proofs of
  ownership in remote storage systems*, CCS 2011.
- **Dropbox API**: the public `files/list_folder`, `list_folder/continue` (cursor) and
  `list_folder/longpoll` endpoints show the cursor + long-poll design in production.

Related designs: [`20-collaborative-editor.md`](20-collaborative-editor.md) (merging instead of
conflicted copies), [`06-chat-system.md`](06-chat-system.md) (the same connection tier),
[`03-key-value-store.md`](03-key-value-store.md) (version vectors and siblings).
