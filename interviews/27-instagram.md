# Design Instagram (photo and video sharing)

> **Asked at:** Meta, Google, Amazon, Microsoft, Snap, Pinterest, TikTok/ByteDance, Netflix and most consumer companies · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`blob_storage`](../blob_storage/), [`networking`](../networking/) (CDN), [`caching`](../caching/), [`messaging`](../messaging/), [`partitioning`](../partitioning/), [`databases`](../databases/), [`architecture`](../architecture/), [`reliability`](../reliability/)
> **Prerequisite reading:** the **feed** half of this problem is [`05-news-feed.md`](05-news-feed.md): read it first, this document does not repeat it. Then multipart uploads, presigned URLs, Haystack/f4, erasure coding and tiers in [`blob_storage`](../blob_storage/) ([`blob_storage/object_store.hpp`](../blob_storage/object_store.hpp), [`blob_storage/durability.hpp`](../blob_storage/durability.hpp)); CDNs and origin shields in [`networking`](../networking/) ([`networking/cdn.hpp`](../networking/cdn.hpp)). Long-form video streaming is [`10-video-streaming.md`](10-video-streaming.md).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

"Design Instagram" is a news feed plus a **media pipeline**. Interviewers who ask it usually want
the second half: how a 25 MB video leaves a phone on a flaky network, becomes a dozen renditions,
lands in storage that grows by hundreds of petabytes a year, and reaches a billion screens through
a CDN, while private accounts, deletions and abuse scanning still work. The feed is a link to
[`05-news-feed.md`](05-news-feed.md) and five minutes of your time.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: photos and short videos, feed + profile + stories, private accounts, scale; agree to treat the feed as solved (05) | You scope to the hard, specific part instead of redoing a generic feed |
| 5–10 | Estimates: uploads/s, ingress, bytes stored per day/year, views/s, egress, transcode compute | You find that video dominates bytes and compute while photos dominate request count |
| 10–15 | API: upload session (resumable, presigned), complete, create post; media URLs; data model: media state machine | Direct-to-storage uploads, idempotency, immutable rendition URLs |
| 15–25 | High-level design: upload path, async processing pipeline, tiered blob storage, CDN read path; the feed as a box | Clean separation of bytes (immutable) from metadata (mutable) |
| 25–40 | Deep dives: upload path; processing pipeline (eager vs lazy renditions); storage layout and tiering; CDN and URL design for public and private media | Numbers: success probability, EC vs replication cost, hit ratios, origin load |
| 40–45 | Failures, abuse and privacy (EXIF, CSAM hashing, decoder sandboxing), cost, evolution | Egress and storage growth as the dominant costs, with levers |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Photos only, or also short video (Reels) and stories? | Video multiplies bytes ~40x per item and adds transcoding |
| Max photo resolution and video length? | Sets rendition ladder, upload sizes and processing time |
| Private accounts and close-friends audiences? | Public media is cacheable anywhere; private media needs signed URLs or authenticated edges |
| Stories expire after 24 h? | Ephemeral content changes the storage lifecycle (but abuse and legal holds may keep it) |
| How fast must a post be visible after "Share"? | Drives a fast path in processing |

**Functional requirements:** upload one or more photos/videos with a caption and audience; view a
feed ([`05-news-feed.md`](05-news-feed.md)), profiles and individual posts with media at the
right size for the device; like and comment (counters as in 05); delete posts; private accounts;
stories that disappear from viewers after 24 h.

**Non-functional requirements**

| Property | Target | Reasoning |
|---|---|---|
| Upload success | ≥ 99.5% of started uploads complete, including flaky mobile networks | Failed uploads are lost content and lost users |
| Time to publish | p95 < 3 s after the last byte for photos; < 30 s for a 30 s video to be watchable | Users wait on the "posting..." bar |
| Media load | p75 time-to-first-image < 300 ms on 4G for feed thumbnails | Perceived speed of the whole app |
| Durability | 11 nines design target for originals of published media | User memories; loss is unforgivable |
| Availability | 99.99% for viewing; 99.9% for uploading (clients retry) | Viewing is the product |
| Privacy | Private media never served to non-followers; deletes take effect for viewers within minutes | Trust and law (GDPR) |

**Reading the targets:** p95 < 3 s means that 95 of every 100 photos are published within 3 s. In 30
days, 99.99% availability allows about 4.3 minutes of failure and 99.9% about 43 minutes. 11 nines
(99.999999999%) means that an item is lost in a given year with chance 1 in 100 billion: about 0.6
items a year among one year's 62 billion uploads.

**Out of scope:** feed ranking and fan-out (05), Explore/recommendations, DMs (06),
notifications (07), live video.

## 2. Back-of-the-envelope estimates

Assumptions (round, labelled; not Instagram's actual numbers): **500 M DAU**; **150 M photos** and
**20 M videos** (average 30 s) uploaded per day; photos resized on the client to ≤ 1440 px,
~500 KB; videos uploaded at ~6 Mb/s; each user sees **200 images** and watches **15 minutes** of
video per day; peak = 3x average for uploads, 2x for viewing.

**Uploads**

```math
\frac{150\text{M} + 20\text{M}}{86{,}400} \approx 1{,}970\ \text{uploads/s avg};\quad \times 3 \approx 5.9\text{k/s peak};\quad \text{holiday spikes} \sim 20\text{k/s}
```

**Ingress bytes**

| Media | Arithmetic | Per day |
|---|---|---|
| Photos | 150 M × 0.5 MB | 75 TB |
| Videos | 30 s × 6 Mb/s = 22.5 MB; × 20 M | 450 TB |
| **Total** | 525 TB / 86,400 s = 6.1 GB/s | **48.6 Gb/s avg, ~146 Gb/s peak** |

**Stored bytes (logical, before redundancy)**

| Media | Per item | Per day |
|---|---|---|
| Photo | original 500 KB + WebP 1080/640/320/150 (~310 KB) + AVIF 1080/640 (~190 KB) ≈ 1 MB | 150 TB |
| Video | original 22.5 MB + ladder 2.5 + 1.2 + 0.6 + 0.3 = 4.6 Mb/s × 30 s ≈ 17 MB, + poster frames ≈ 40 MB | 800 TB |
| **Total** | | **~950 TB/day ≈ 347 PB/year** |

With 3x replication that is ~1.04 EB of raw disk per year of uploads; with erasure coding at
1.4x overhead (RS(10,4)) ~486 PB (section 6.3).

**Views and egress**

```math
\text{images: } \frac{500\text{M} \times 200}{86{,}400} \approx 1.16\text{M req/s avg};\quad \times 100\ \text{KB} \approx 116\ \text{GB/s} \approx 0.93\ \text{Tb/s}
```

```math
\text{video: } \frac{500\text{M} \times 900\ \text{s}}{86{,}400} \approx 5.2\text{M concurrent streams};\quad \times 1.5\ \text{Mb/s} \approx 7.8\ \text{Tb/s avg},\ \sim 15.6\ \text{Tb/s peak}
```

(The number of concurrent streams is Little's law: people watching at once = viewing seconds per day
÷ seconds in a day.) Total egress ≈ **8.7 Tb/s average** ≈ 1.09 TB/s × 2.59 M s ≈ **2.8 EB per
month**.

**Processing compute**

- Photos: ~0.5 CPU-seconds each (decode, orient, strip EXIF, 6 encodes; AVIF is the slow one):
  150 M × 0.5 = 75 M CPU-s/day = **~870 cores** average, ~2.6 k at peak.
- Video: using the [`estimation`](../estimation/) rule of ~4 CPU-hours per video-hour per
  rendition, 4 renditions × 4 × 30 s / 3,600 s = 0.133 CPU-hours = 8 CPU-minutes per video;
  × 20 M = 2.67 M CPU-hours/day = **~111 k cores** around the clock.

**Metadata:** ~1 KB per media row × 170 M/day = 170 GB/day (62 TB/year): tiny next to the bytes.

**So what.**
1. **Video is ~85% of stored bytes, ~90% of egress and ~99% of processing compute**; photos are
   ~16% of stored bytes and ~10% of egress but about half of all CDN requests (1.16 M/s vs ~1.3 M/s of 4 s video segments),
   so they need a small-object store and a high CDN hit ratio.
2. **48.6 Gb/s of uploads must not touch application servers**: presigned, resumable uploads
   straight to storage, at an edge close to the user.
3. **Storage grows ~350 PB a year and never shrinks by itself**: redundancy scheme, tiering and
   which renditions to keep are multi-million-dollar decisions.
4. **Egress (~2.8 EB/month) is the largest bill**: CDN hit ratio, codecs and serving the right size
   are the levers.

## 3. API design

**1. Create an upload session** (idempotent; the client may retry after a timeout):

```http
POST /v1/media/uploads
Idempotency-Key: 5d1f...
```

```json
{ "type": "video", "bytes": 23592960, "sha256": "9f2c...e1", "mime": "video/mp4",
  "width": 1080, "height": 1920, "duration_ms": 30000 }
```

```json
200 OK
{ "media_id": "3170012345678901248",
  "upload": { "protocol": "resumable", "url": "https://upload-bom.example.com/u/3170012345678901248?sig=...&exp=1763469600",
              "chunk_bytes": 8388608, "expires_at": "2026-11-18T13:00:00Z" } }
```

The URL points at an **upload edge** near the user (here Mumbai), signed for one media id and
method with a short expiry ([`blob_storage`](../blob_storage/) presigned URLs).

**2. Upload chunks** (resumable; any chunk can be retried; the server reports its committed offset):

```http
PUT /u/3170012345678901248?sig=...   Content-Range: bytes 8388608-16777215/23592960   → 308 Resume Incomplete, Range: bytes=0-16777215
HEAD /u/3170012345678901248?sig=...  → 200, Upload-Offset: 16777216
```

**3. Complete** → the server verifies size and SHA-256 end to end, then starts processing:

```json
POST /v1/media/3170012345678901248:complete  { "sha256": "9f2c...e1" }
→ 202 { "media_id": "3170012345678901248", "state": "PROCESSING" }
```

**4. Create the post** (may be called before processing finishes; the server publishes when the
minimum renditions are ready):

```json
POST /v1/posts   Idempotency-Key: 1b7e...
{ "media_ids": ["3170012345678901248"], "caption": "Monsoon", "audience": "followers",
  "location_id": null }
→ 201 { "post_id": "3170012399999901248", "state": "PUBLISHING" }
```

**5. Read media metadata** (embedded in feed and post responses):

```json
{ "media_id": "3170012345678901248", "type": "video", "state": "READY",
  "poster": "https://cdn.example.com/v/3170012345678901248/poster_v1_640.webp",
  "manifest": "https://cdn.example.com/v/3170012345678901248/v1/master.m3u8",
  "renditions": [ { "w": 1080, "fmt": "avif", "url": "https://cdn.example.com/p/3170.../v1_1080.avif" },
                  { "w": 640,  "fmt": "webp", "url": "https://cdn.example.com/p/3170.../v1_640.webp" } ] }
```

Media URLs are **immutable and versioned** (`v1`): an edit creates `v2`, so every response can be
cached for a year (`Cache-Control: public, max-age=31536000, immutable`). For private accounts the
URL also carries `exp` and `sig` parameters (section 6.4).

**Errors and limits:** `413 MEDIA_TOO_LARGE`, `415 UNSUPPORTED_MEDIA`, `409 UPLOAD_INCOMPLETE` on
complete with missing bytes, `422 CHECKSUM_MISMATCH`; per-user upload rate limits (token bucket,
[`reliability`](../reliability/)) and per-day byte quotas for new accounts.

## 4. Data model and storage choice

**Metadata** (sharded SQL, like posts in 05; IDs embed the logical shard of the owner, the
Instagram ID scheme in [`partitioning/ids.hpp`](../partitioning/ids.hpp)):

```sql
CREATE TABLE media (
  media_id      BIGINT PRIMARY KEY,        -- 41 bits ms, 13 bits logical shard, 10 bits seq
  owner_id      BIGINT NOT NULL,
  type          TINYINT NOT NULL,          -- photo, video
  state         TINYINT NOT NULL,          -- UPLOADING, UPLOADED, PROCESSING, READY, FAILED, DELETED
  version       INT NOT NULL DEFAULT 1,    -- bumps on edit; part of every URL
  original_key  VARBINARY(64),             -- blob key of the original
  sha256        BINARY(32),
  width INT, height INT, duration_ms INT,
  renditions    JSON,                      -- [{name, fmt, codec, w, h, bytes, blob_key}]
  storage_tier  TINYINT,                   -- HOT, WARM, COLD
  moderation    TINYINT,                   -- PENDING, CLEAR, BLOCKED, REVIEW
  created_at    TIMESTAMP(3), deleted_at TIMESTAMP(3) NULL,
  KEY by_owner (owner_id, media_id DESC)
);
```

**Upload sessions** (Redis, TTL 24 h): `up:{media_id}` → committed offset, chunk checksums, owner,
expected size and hash. **Processing state** lives in the workflow engine (section 6.2), keyed
by `(media_id, version)`.

**Bytes** (blob storage, never in the database):

| Object | Key | Size | Store |
|---|---|---|---|
| Original | `orig/{media_id}/v{n}` | 0.5 MB photo, ~22 MB video | Object store; hot → warm/cold after ~30–90 days |
| Photo renditions | `r/{media_id}/v{n}_{w}.{fmt}` | 8–200 KB | Small-object store: packed volumes with an in-memory index (Haystack-style) |
| Video segments | `v/{media_id}/v{n}/{rendition}/{seg}.m4s` + manifests | 2–6 s each, ~0.2–2 MB | Object store, CDN-fronted |

**Why split metadata from bytes.** Metadata is small, mutable, transactional (state machine,
privacy, deletes) and read on every feed hydration; bytes are huge, immutable and read through a
CDN. Strong consistency is needed only for the metadata pointer (`READY`, `version`,
`deleted_at`): once the pointer says v1 is ready, the v1 bytes never change, so caches anywhere
are correct by construction ([`blob_storage`](../blob_storage/) makes the same argument for S3's
consistency).

**Access patterns**

| Access pattern | Rate (peak) | Served by |
|---|---|---|
| Create upload session / complete | ~6 k/s | Upload service + Redis + media DB |
| Upload chunk | ~146 Gb/s | Upload edge → object store (no app servers) |
| Processing job state transitions | ~30 k/s (5 steps × 6 k/s) | Workflow engine + media DB |
| Hydrate media metadata in feeds | ~3.5 M/s (from 05) | Media cache (look-aside) → media DB |
| Fetch image renditions | ~2.3 M req/s | CDN; ~5% misses to origin shield → small-object store |
| Fetch video segments | ~15.6 Tb/s | CDN; misses → object store |
| Profile grid | ~50 k/s | `by_owner` index + cache |

## 5. High-level design

```mermaid
flowchart LR
    APP["Mobile app"] --> GW["API gateway"]
    GW --> UPS["Upload service<br/>sessions, presigned URLs"]
    GW --> PSV["Post service"]
    APP -->|"resumable chunks"| UE["Upload edge PoP"]
    UE --> RAW[("Object store<br/>originals, hot")]
    RAW -->|"object created event"| K["Kafka: media-events"]
    K --> WF["Processing workflow<br/>durable, per media"]
    WF --> IMG["Image workers<br/>sandboxed decoders"]
    WF --> VID["Video transcoders<br/>CPU, GPU or ASIC"]
    WF --> MOD["Integrity checks<br/>hash match, classifiers"]
    IMG --> HAY[("Small-object store<br/>packed volumes")]
    VID --> SEG[("Object store<br/>video segments")]
    WF --> MDB[("Media metadata DB")]
    PSV --> MDB
    PSV -->|"PostPublished"| FEED["Feed fan-out<br/>see 05-news-feed"]
    APP -->|"GET media"| CDN["CDN edge"]
    CDN --> SH["Origin shield"]
    SH --> ORG["Media origin<br/>auth for private, range"]
    ORG --> HAY
    ORG --> SEG
    TIER["Lifecycle and tiering<br/>EC warm tier"] --> RAW
```

**Write path (the critical path).** The app creates an upload session, uploads chunks directly to
the nearest upload edge (which forwards to the object store in the home region), completes, and
creates the post. The object store emits an event; a **durable workflow** per media item runs the
steps (validate → strip metadata → integrity checks → fast renditions → publish → full renditions
→ tiering). The post becomes visible when the **minimum renditions** exist; the feed fan-out of 05
then starts.

```mermaid
sequenceDiagram
    participant A as App
    participant U as Upload service
    participant E as Upload edge
    participant O as Object store
    participant W as Workflow
    participant I as Image workers
    participant M as Media DB
    participant P as Post service
    participant F as Feed fan-out
    A->>A: user picks photo, client resizes to 1440 px
    A->>U: create upload session, size and sha256
    U->>M: insert media UPLOADING
    U-->>A: media_id, presigned resumable URL
    Note over A,E: upload starts while the user edits the caption
    A->>E: PUT chunks, retry failed chunks only
    E->>O: write original
    A->>U: complete with sha256
    U->>O: verify size and checksum
    U->>M: state UPLOADED
    O->>W: object created event
    W->>I: strip EXIF, hash match, 1080 and 150 px renditions
    I-->>W: fast renditions stored
    W->>M: state READY, renditions v1
    A->>P: create post with media_id
    P->>M: check READY and owner
    P->>F: PostPublished
    P-->>A: 201 published
    W->>I: remaining sizes and AVIF, in background
```

**Read path.** The app gets media URLs inside feed and post responses (hydrated as in 05), picks
the rendition for its screen width, pixel density and network, and fetches from the CDN. Misses
go to an **origin shield** (one regional cache collapsing misses from many edges), then to the
media origin, which checks authorization for private media and reads the small-object store or
the segment store.

```mermaid
sequenceDiagram
    participant A as App
    participant C as CDN edge
    participant S as Origin shield
    participant G as Media origin
    participant H as Small-object store
    A->>C: GET p/3170/v1_640.webp, signed if private
    C->>C: verify signature and expiry at the edge
    alt edge hit, about 95 percent
        C-->>A: 200 from edge cache
    else edge miss
        C->>S: GET same cache key, signature excluded
        alt shield hit
            S-->>C: 200
        else shield miss
            S->>G: GET
            G->>H: read needle by media key, one disk seek
            H-->>G: bytes
            G-->>S: 200, Cache-Control immutable
            S-->>C: 200
        end
        C-->>A: 200
    end
```

## 6. Deep dives

### 6.1 The upload path: from a flaky phone network to durable storage

**The problem.** A 22.5 MB video over a 5 Mb/s mobile uplink takes 22.5 × 8 / 5 = **36 s**. If the
connection drops with probability ~2% per minute (assumed), a single-stream upload succeeds only if
every minute of it survives: $0.98^{0.6} = 0.99$; at 1 Mb/s (180 s) only $0.98^3 = 0.94$; a 300 MB
long video at 2 Mb/s (20 min) only $0.98^{20} = 0.67$. Restarting from zero after a drop wastes the
user's data plan and time.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Through API servers | App POSTs bytes to the app tier, which writes to storage | Simple auth | 48.6 Gb/s through stateful app servers; double bandwidth; long-held requests | Never at scale |
| Single presigned PUT | API signs a URL; app PUTs directly to storage | No app servers in the path | Any drop restarts the whole file | Small photos on good networks |
| **Resumable chunked upload** | Session with server-side committed offset; 8 MiB chunks; retry or resume from the offset ([`blob_storage`](../blob_storage/) multipart and resumable) | Only failed chunks are resent; survives app restarts | Session state; chunk bookkeeping; ~3 round trips overhead | Videos and large photos (default) |
| **Upload edge (acceleration)** | Terminate TCP/TLS at a nearby PoP, forward over the provider's backbone | Lower RTT → faster TCP ramp and fewer drops ([`networking`](../networking/)) | Edge infrastructure; cross-region forwarding | Global user base |

**Choice:** resumable chunks to an upload edge for everything above ~1 MB, single presigned PUT
for small photos. With 8 MiB chunks, a chunk on a 5 Mb/s link takes 13 s and fails with
probability ~0.45%, costing 13 s rather than the whole upload.

**Make it feel instant (the UX trick).** Start uploading as soon as the user selects the media,
while they choose filters and type the caption; "Share" then only creates the post. Instagram's
early team described this optimistic upload in talks, and it is widely cited as why posting felt
instant. If the user abandons, the session expires after 24 h and lifecycle rules delete the
orphaned object (an unfinished multipart upload still costs storage until it is aborted).

**Shrink on the client.** Resizing a 12 MP, 3–5 MB camera JPEG to 1440 px (~500 KB) before upload
cuts upload bytes ~6–10x and server decode time, at the cost of never having the full-resolution
original. That is a product decision (photo-print products would refuse it); for a social feed
displayed at ≤ 1440 px it is the right one.

**Integrity and idempotency.** The client sends the SHA-256 at session creation; each chunk carries
a CRC; `complete` verifies the assembled object end to end before the state becomes `UPLOADED`
(checksums carried from the source, [`blob_storage`](../blob_storage/) integrity). Session
creation and post creation take idempotency keys, so a retry after a timeout never creates two
posts.

**Dedupe?** Content addressing by SHA-256 would store a viral meme once. But cross-user dedupe
leaks information (an upload that completes instantly reveals that someone else already uploaded
that exact file) and complicates deletion (a refcounted blob is only deleted when the last owner
deletes it, the GC race in [`blob_storage/object_store.hpp`](../blob_storage/object_store.hpp)).
**Choice:** dedupe only within one user's uploads (retries, re-posts); rely on renditions being
small and tiering for the rest.

### 6.2 The processing pipeline: what to compute, when, and for whom

**The problem.** Each upload needs several steps that can fail independently (decode, transcode,
classify). The post must be visible in seconds, yet a full video ladder takes minutes of CPU, and
most uploads are watched little: popularity is heavily skewed, so expensive work on every upload
is mostly wasted.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Synchronous in the upload request | Process before returning | Simple | Request holds for seconds to minutes; retries redo work | Tiny thumbnails only |
| Queue + stateless workers | One job per step, chained through queues | Scales, decoupled | Step ordering, partial failure and retries hand-rolled across queues | Simple pipelines |
| **Durable workflow per media item** | Orchestrated DAG with persisted progress, retries per step, timeouts, compensations (Temporal/Step Functions style, [`architecture`](../architecture/)) | Exactly-once step *effects* with idempotent steps; resumes after crashes; visible state | A workflow engine to run | Multi-step media pipelines (default) |
| On-the-fly at the CDN/origin | Resize on first request, cache the result | No wasted renditions | First-view latency; CPU on the read path; cache-key explosion | Rare sizes, long-tail formats |

**Choice: durable workflow with a fast path and popularity-driven extras.**

1. **Fast path (seconds):** validate, auto-orient, strip EXIF (GPS!), integrity hash match,
   then for photos a 1080 px and a 150 px thumbnail (WebP); for videos one H.264 rendition
   (~720p) plus a poster frame. Mark `READY` → the post publishes. Budget: ~1–2 s for photos,
   about the clip length for short videos on a fast encoder.
2. **Background:** remaining photo sizes and AVIF; for video the full ABR ladder (HLS/DASH
   segments).
3. **Popularity-driven:** advanced codecs (VP9, AV1) and extra renditions only for media that
   accumulate views (e.g. after 1,000 plays), triggered by a view-count stream job
   ([`stream_processing`](../stream_processing/)). Instagram described in 2022 cutting the compute
   for its basic video encodings by 94% by repackaging frames from encodings it already produced
   instead of encoding twice, and spending the saved compute on advanced encodings for more
   watch time: the "spend compute where the views are" principle.

**Compute arithmetic.** If only ~10% of videos get the full ladder and advanced codecs eagerly, and
the fast path is one rendition, the 111 k-core estimate falls to roughly
20 M × (1 rendition × 2 CPU-minutes) + 2 M × 8 CPU-minutes ≈ 56 M CPU-minutes/day ≈ **39 k cores**,
a ~3x saving, before hardware encoders (Meta announced its own video-processing ASIC, MSVP, in
2023).

**Idempotency.** Every step writes its outputs to deterministic keys
(`r/{media_id}/v{n}_{w}.{fmt}`) and records completion in the workflow, so a retried step
overwrites the same object with the same bytes. Poison inputs (a malformed file that crashes the
decoder) go to a DLQ after N attempts and the media becomes `FAILED` with a user-visible error,
not an infinite retry ([`messaging`](../messaging/)).

**Moderation placement.** Hash matching against known illegal or violating content (perceptual
hashes such as PhotoDNA or PDQ) is cheap and runs **before** publish: a match blocks the post.
Classifier-based checks are slower and probabilistic: run them right after publish and remove or
down-rank asynchronously, otherwise every post waits on a model.

### 6.3 Storage layout and lifecycle: 350 PB a year that never goes away

**The small-object problem.** Photo renditions are 8–200 KB. Stored as one file each on a
general file system, a read costs several disk I/Os (directory, inode, data). Facebook's Haystack
paper describes exactly this at photo scale and the fix: pack objects ("needles") into large
append-only volume files with an in-memory index `key → (volume, offset, size)`, so a read is
**one disk seek** ([`blob_storage`](../blob_storage/), section on Haystack). A disk doing ~150
random reads/s serves ~150 photos/s instead of ~50 with 3 I/Os each: 3x fewer disks for the same
load. Deletes set a flag; compaction reclaims space.

**Temperature.** Views of a post concentrate in its first days; older media is read rarely but
must stay durable. That justifies two tiers:

| Option | How it works | Storage overhead | Pros | Cons | Use when |
|---|---|---|---|---|---|
| 3x replication everywhere | Three full copies | 3.0x | Fast reads and repair | Most expensive | Hot tier (first ~30 days) |
| **Erasure coding RS(10,4)** | 10 data + 4 parity shards, any 10 rebuild: two points fix a line, and in the same way any 10 points fix the curve through all 14 ([`blob_storage`](../blob_storage/) `reed_solomon.hpp`) | 1.4x | Survives 4 losses at under half the bytes | Degraded reads and repair touch 10 nodes | Warm tier |
| EC with cross-datacenter XOR | RS within a DC plus XOR across DCs (f4) | 1.4 × 1.5 = 2.1x incl. DC-loss tolerance (two blocks and their XOR, in three DCs, cost 1.5x) | Survives a datacenter loss without 2 full copies | Complex recovery | Warm tier at Meta scale |
| Archive tier (cloud cold storage) | Provider-managed deep archive | provider pricing | Cheapest per GB | Minutes-to-hours retrieval, minimum durations | Originals of old videos |

**The arithmetic for one year of uploads (347 PB logical).** At an assumed \$5 per raw
TB-month fully loaded (the [`blob_storage`](../blob_storage/) assumption):

```math
3\times: 347 \times 3 = 1{,}041\ \text{PB raw} \Rightarrow \$5.2\text{M/month};\qquad \text{RS}(10,4): 347 \times 1.4 = 486\ \text{PB} \Rightarrow \$2.4\text{M/month}
```

Moving everything older than 30 days to EC saves ~\$2.8 M per month *for each year of data*,
and the saving compounds because storage accumulates. Keep only the first month (~28 PB logical,
~85 PB raw) replicated 3x for fast reads and cheap repair.

**What to keep.** Renditions can be regenerated from originals; originals cannot. So for cold
media: keep the original (EC, or archive for videos), drop rarely-requested renditions and
regenerate on demand (section 6.2's on-the-fly option, rate-limited). For videos the original
(22.5 MB) is larger than the whole ladder (~17 MB); some services keep only a high-quality
mezzanine encoding instead. State the trade-off: future re-encodes with better codecs need a good
source.

**Durability.** Model it, don't assert it: [`blob_storage/durability.hpp`](../blob_storage/durability.hpp)
computes the annual loss probability from disk failure and repair rates. Repair time (MTTR) is a
durability knob as large as the code itself: RS(10,4) with a 24 h repair is far more durable than
with a 7-day repair. Scrub continuously; bit rot is real at this scale.

**Deletion.** A user deletes a post: set `deleted_at` (viewers stop seeing it at once, because
every URL is minted from metadata), invalidate media metadata caches, then physically delete
renditions and originals asynchronously (compaction for packed volumes, EC stripe rewrites,
backup expiry). Physical erasure across EC stripes and backups is slow; **crypto-shredding**
(encrypt each user's media with a per-user key, delete the key) makes deletion provable and
immediate, at the cost of key-management infrastructure.

### 6.4 Serving: CDN, URL design, responsive images and private media

**Hit ratio and origin load.** For an object requested at rate λ at one PoP and kept for time T, a
TTL cache hits with probability $\lambda T / (1 + \lambda T)$ (`cdn.hpp` in
[`networking`](../networking/)). One miss starts $T$ seconds in which $\lambda T$ more requests
arrive and hit. With $\lambda T = 1$ half of the requests hit, with $\lambda T = 99$ it is 99%.
Fresh, popular media at every PoP: λT ≫ 1, near-100% hits. The long tail (a two-year-old post viewed
once a day worldwide) has λT ≪ 1 at any single PoP: almost always a miss. An **origin shield** turns
N PoPs' misses for the same object into one origin fetch. With an overall 95% edge hit ratio, photo
origin traffic is 5% × 0.93 Tb/s ≈ **47 Gb/s** and ~58 k req/s at the small-object store on average,
and twice that at peak: 5% × 2.3 M ≈ **116 k req/s**. The peak is what you size Haystack-style
machines for, by IOPS, not bytes: at ~150 reads/s per disk it needs about 770 disks.

| Decision | Options | Choice and why |
|---|---|---|
| Cache invalidation | Purge on change vs immutable URLs | **Immutable, versioned URLs**: edits mint `v2`; nothing is ever purged except for deletes and legal removals |
| Formats | `Vary: Accept` content negotiation vs format in the URL | **Format in the URL**, chosen by the app from its decoder support: `Vary` fragments the cache key and many CDNs handle it poorly |
| Sizes | Pre-generate a fixed ladder vs resize on request | **Fixed ladder** (150/320/640/1080/1440): bounded cache keys, high hit ratios; on-the-fly only for rare sizes |
| Private media | Public URLs, signed URLs, or authenticated edge | **Signed URLs** (`exp`, `sig` over media id, version and viewer scope) verified at the edge, with the signature **excluded from the cache key** so all authorized viewers share one cached copy |
| Prefetch | None vs prefetch the next N feed items | Prefetch the next 3–5 images at low priority on Wi-Fi or good cellular; video: first segment only |

**Private accounts and the revocation window.** A signed URL is a bearer token until it expires.
If an account turns private or a follower is removed, URLs already handed out keep working until
`exp`, and edge copies remain until evicted. Pick the expiry deliberately (e.g. 1–6 hours) and
state it as the revocation window; for deletions and legal takedowns, purge the CDN by key in
addition to flipping metadata. The pure alternative, per-request authorization at the edge with a
session token, closes the window but costs an auth check per image request (~2.3 M/s at peak)
and couples the CDN to your auth service's availability.

**Right size, right codec.** The app requests width ≈ display width × pixel density, capped by
network quality (cellular → one size smaller). AVIF at the same visual quality is typically
tens of percent smaller than JPEG/WebP for photos; since images are ~10% of egress, the bigger
lever is the **video ladder and codec** (section 11).

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x uploads | Transcode compute (~1 M cores eager), ingress ~0.5 Tb/s | Popularity-driven encoding, hardware encoders (GPU/ASIC), more upload edges |
| 10x storage (multi-EB) | Raw disk spend, repair traffic, metadata of the blob index | EC for everything past 30 days, archive tier for old originals, rendition pruning, bigger packed volumes |
| 10x views | CDN egress and PoP capacity | Caches inside ISP networks (the Netflix Open Connect model, [`networking`](../networking/)), better codecs, adaptive sizes |
| Global | Upload latency far from storage; residency laws | Upload edges everywhere; home-region storage per user with async cross-region replication of popular media |
| New formats (HDR, longer video) | Ladder size, decoder risk | Versioned pipelines (`v{n}` per rendition set), backfill re-encodes by popularity |

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Mobile network drops mid-upload | Chunk errors | Resume from committed offset; background upload continues after app is backgrounded (OS background transfer APIs) | None, slower post |
| Processing backlog (e.g. holiday spike, 10x) | Workflow queue age | Fast path has reserved capacity; background renditions and advanced codecs deferred; autoscale | Posts still publish; some formats later |
| Decoder crash on a malformed file | Worker crash loop | Sandboxed workers; DLQ after N tries; mark `FAILED` | That upload fails with a clear error |
| Disk/node loss in hot tier | Storage health | Read from replicas; re-replicate | None |
| Many disks lost in warm tier (correlated) | Scrubber, repair queue depth | EC repair (any 10 of 14); prioritize stripes with the fewest surviving shards | Degraded read latency on affected media |
| CDN provider/PoP outage | RUM error rates by PoP | Multi-CDN steering by DNS/GSLB | Brief slower loads |
| Origin overload after mass cache eviction | Shield miss rate, origin QPS | Origin shield, request coalescing, serve smaller rendition as fallback | Slower images |

## 9. Security, privacy and abuse

- **Untrusted input to complex parsers.** Image and video decoders are large C/C++ code bases with
  a history of memory-safety bugs (for example the 2023 libwebp heap overflow, CVE-2023-4863,
  exploited in the wild). Decode in sandboxed, unprivileged workers with no network access except
  to fetch input and write output; re-encode everything (never serve the uploaded bytes to other
  users).
- **Location privacy.** Strip EXIF/XMP metadata (GPS, device serials) from every served rendition;
  keep it only if the user explicitly attached a location, and then as structured metadata.
- **Child safety and illegal content.** Hash-match uploads against industry hash lists (PhotoDNA,
  PDQ/TMK+PDQF, which Meta open-sourced in 2019) before publish; route matches to specialist
  review and legal reporting; preserve evidence under legal hold even if the user deletes.
- **Private media.** Signed, expiring URLs scoped to media id and version; authorization decided
  from metadata at URL-minting time; audit the revocation window (section 6.4).
- **Deletion and GDPR.** Metadata tombstone (instant), cache purge, async physical deletion with an
  SLA, crypto-shredding for provable erasure (section 6.3).

## 10. Observability and SLOs

| SLI | SLO | How measured |
|---|---|---|
| Upload success | ≥ 99.5% of sessions with ≥ 1 chunk reach `UPLOADED` within 24 h | Session state funnel |
| Time to publish | p95 < 3 s (photo) after complete | Workflow timestamps |
| Processing freshness | p99 fast-path queue age < 10 s | Workflow queue metrics |
| Image load | p75 < 300 ms time-to-first-image on 4G | **Real user monitoring** from the app, by country, network, CDN |
| CDN hit ratio | ≥ 95% bytes, by content type | CDN logs |
| Durability | 0 objects unrecoverable; repair queue age < 24 h | Scrubber and repair metrics |

Dashboards: upload funnel by platform and network type (where do sessions die?), chunk retry
rate, processing stage latency and failure reasons, transcode cores in use vs backlog, storage
growth per tier, egress by rendition and codec (the cost dashboard), signed-URL validation failures
(clock skew bugs), 404s on rendition URLs (pipeline bugs).

## 11. Cost

Assumptions (approximate, labelled): own-fleet storage **\$5 per raw TB-month** fully loaded;
public object storage **\$0.023/GB-month** (S3 Standard list price, for comparison); CDN egress at
multi-exabyte scale **~\$0.005/GB** (deeply negotiated or self-built edge; list prices are many
times higher); compute **\~\$22 per core-month** (\~\$0.03 per core-hour).

| Item | Arithmetic | \$/month |
|---|---|---|
| **Egress** | 2.8 EB = 2.8 billion GB × \$0.005 | **14,000,000** |
| Storage, end of year 1 (hot 3x + warm EC) | 85 PB + 319 PB × 1.4 = 532 PB raw × 1,000 × \$5 | 2,660,000 |
| Same data on public object storage (comparison) | 347 PB × \$23/TB | 7,980,000 |
| Video transcoding, eager full ladder | 111 k cores × \$22 | 2,440,000 |
| Video transcoding, popularity-driven | 39 k cores × \$22 | 860,000 |
| Photo processing | ~2.6 k cores × \$22 | 57,000 |
| Upload edges, origin, metadata, workflow | ~1,000 boxes × \$500 (assumed) | 500,000 |

(The hot tier is the last 30 days: ~28.5 PB logical × 3 ≈ 85 PB raw; the remaining ~319 PB is
EC-coded at 1.4x.)

**Reading it.** Egress is the bill. Levers in order: (1) **video bits per view**: better codecs
for popular videos (the views concentrate there, so re-encoding the top few percent covers most
watch time), ladder tuned per content, start smaller and adapt; (2) **CDN economics**: caches
inside ISP networks turn transit into a hardware cost; (3) **storage**: EC after 30 days,
archive for cold originals, prune unwatched renditions (each year of uploads otherwise costs
\$2.7 M/month forever); (4) **compute**: popularity-driven encoding saves ~\$1.6 M/month.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Upload, store in S3, CDN, feed | Separates feed (05) from media; resumable uploads; fast-path publish; private media | Scopes to media explicitly; asks about video share, privacy, deletion and abuse obligations; sets time-to-publish and upload-success SLOs |
| Data & storage | Blob store + metadata table | State machine per media, immutable versioned keys, small-object packing, hot/warm tiers | EC vs replication with the \$ arithmetic, rendition retention policy (regenerate vs keep), crypto-shredding for deletion, durability modelled with MTTR |
| Scaling | CDN in front | Origin shield, hit-ratio math, Little's-law-sized processing pools | Popularity-driven processing and encoding, ISP-embedded caches, multi-region upload edges, compounding storage growth plan |
| Failure handling | Retries | Chunk-level resume, durable workflow, DLQ for poison media | Sandboxed decoders as a security boundary; processing backlog degrades to fast path only; correlated-failure repair priority |
| Cost / operability | Not discussed | Storage per year | Full bill with egress as #1, ordered levers; upload funnel and RUM as the operating dashboards |
| Evolution | — | New sizes or formats | Versioned rendition sets with popularity-ordered backfills; storage-layout migrations via metadata pointer flips |

**Principal-only insights for this problem**

1. **Popularity skew should drive every expensive decision.** Encoding, replication, caching
   and even which renditions exist should be proportional to expected views. Eager full
   processing of every upload spends most of the compute on media almost nobody watches; Instagram's
   2022 encoding change is a public example of reallocating compute to where watch time is.
2. **Bytes immutable, metadata mutable.** Put every mutable fact (privacy, deletion, edits,
   moderation) in the metadata pointer and keep bytes write-once under versioned keys. CDN
   caching becomes correct by construction, consistency is needed only on a tiny row, and
   storage migrations are pointer flips. The price is a revocation window for already-issued
   URLs, which you must size and state.
3. **Storage is a ratchet.** ~350 PB a year accumulates forever; a choice made today (3x vs EC,
   keeping originals, rendition count) is paid every month for years. Model the 3-year cost, not
   the first month.
4. **Upload is a UX problem before it is a storage problem.** Optimistic background upload,
   client-side resizing and resumable chunks make posting feel instant and lift upload success
   on bad networks, which is where growth markets are. A perfect backend behind a 94% upload
   success rate on 2G loses content.
5. **The media pipeline is your largest attack surface.** Every upload is untrusted input to
   complex decoders on machines near your storage. Sandboxing, re-encoding and pre-publish hash
   matching are not optional add-ons; they shape the pipeline's topology.
6. **The CDN is a build-vs-buy decision worth more than the rest of the system.** At 2.8 EB/month,
   the gap between a ~\$0.02/GB commercial rate and ~\$0.005/GB for a self-built edge with caches
   inside ISP networks is 2.8 billion GB × \$0.015 ≈ \$42 M/month, more than storage and compute
   combined. That is why companies at this scale run their own edge and peer directly with ISPs;
   well below this scale the fixed cost of an edge network dominates: buy (and negotiate) instead.

## 13. Common mistakes and red flags

- Spending the interview on the feed and leaving media at "store it in S3".
- Uploading bytes through application servers, or single-shot uploads for large videos.
- Storing images as database BLOBs, or small renditions as one file each on a general file system
  at scale.
- Mutable URLs with CDN purges on every edit instead of versioned immutable URLs.
- Eagerly generating every format and size for every upload regardless of popularity.
- Including the URL signature in the CDN cache key (each viewer gets a separate cached copy, hit
  ratio collapses).
- Serving uploaded bytes unmodified (EXIF GPS leaks, decoder exploits propagate).
- No cost discussion, or optimizing metadata storage while egress is the bill.

## 14. Follow-up questions

1. **A user edits a photo's filter after posting. What happens?**

   <details><summary>Answer</summary>

   The app uploads the edited image (or the server re-renders from the original with the new
   filter parameters), the workflow produces a new rendition set `v2`, and metadata flips
   `version` from 1 to 2 atomically. New feed hydrations mint `v2` URLs; `v1` objects stay valid
   for clients holding old URLs until a grace period passes, then are garbage-collected. No CDN
   purge is needed because `v2` URLs have never been cached.

   </details>

2. **How do stories that expire after 24 hours change storage?**

   <details><summary>Answer</summary>

   Viewers stop seeing a story at 24 h (metadata), but the owner keeps an archive and integrity or
   legal holds may retain it, so bytes aren't necessarily deleted. Stories are viewed intensely for
   a day, then rarely: keep them in the hot tier for 24–48 h, then move originals straight to cold
   storage and drop renditions (regenerate if the owner opens the archive). Expiry is a metadata
   event; the CDN serves them under short-lived signed URLs so expired stories can't be fetched.

   </details>

3. **Estimate the origin load if the CDN hit ratio drops from 95% to 90%.**

   <details><summary>Answer</summary>

   Origin traffic is $(1 - h)$ of the total: photos 0.05 × 0.93 Tb/s ≈ 47 Gb/s becomes 0.10 × 0.93 ≈
   93 Gb/s and ~58 k → ~116 k req/s at the small-object store; video origin traffic doubles from
   ~390 Gb/s to ~780 Gb/s. These are averages: at peak everything is 2x, so the store must survive
   ~232 k req/s. A 5-point hit-ratio drop **doubles** origin load, which is why hit ratio is an SLO
   and why mass evictions (a CDN config change, a new URL scheme) are dangerous.

   </details>

4. **How would you implement an "Add to story" reshare without copying bytes?**

   <details><summary>Answer</summary>

   The reshare creates new metadata (a story item referencing the original `media_id` and
   version) and no new bytes; the URLs point at the same rendition objects, so CDN caches are
   shared. Authorization comes from the reshare's audience plus the original's visibility (if the
   original becomes private or deleted, the reshare stops rendering). This is reference counting
   in metadata, not dedupe in storage.

   </details>

5. **Your upload success rate dropped from 99.6% to 97% in one country. Debug.**

   <details><summary>Answer</summary>

   Break the funnel down: session created → first chunk → last chunk → complete, by network type,
   app version and upload edge. A drop at first chunk points to the edge (TLS errors, routing, a
   PoP outage, DNS steering to a far PoP); drops mid-upload point to network conditions or chunk
   size (too large for the RTT/loss); drops at complete point to checksum mismatches (an app bug).
   Compare with a neighbouring country on the same edge; check recent app releases.

   </details>

6. **Should you keep the original upload forever?**

   <details><summary>Answer</summary>

   For photos, yes: ~0.5 MB is the only good source for future formats and re-renders, and it is
   cheap. One year of photo originals is 150 M × 365 × 0.5 MB ≈ 27 PB logical; EC-coded at 1.4x
   that is ~38 PB raw × \$5,000 per PB-month ≈ \$190 k/month. For videos the original (22.5 MB)
   is bigger than the whole ladder; keep a high-quality mezzanine encoding instead, or move
   originals to archive storage after ~90 days. Decide per media type with the 3-year cost in
   view, because the decision applies to every year of uploads.

   </details>

7. **A celebrity posts a video and 50 M people open it within an hour. What breaks?**

   <details><summary>Answer</summary>

   Not the CDN for the bytes (one object, hot everywhere, near-100% hits after the first request
   per PoP; the shield coalesces the first misses). The risks are the first minutes (all PoPs miss
   simultaneously: shield + request coalescing protect the origin), metadata hydration of that one
   post (hot key: in-process L1, as in 05), and like/view counters (sharded counters). Pre-warm the
   CDN for known high-profile accounts by pushing the first segments to PoPs on publish.

   </details>

8. **How would you move from a public cloud object store to your own storage?**

   <details><summary>Answer</summary>

   Instagram moved from AWS to Facebook's data centers in 2014; the pattern: build the new store,
   write new uploads to both (or new-only with fallback reads to the old), backfill old objects in
   the background with checksum verification, flip per-object pointers in metadata, read through
   the pointer so there is no global cutover, and delete from the old store after a grace period.
   Egress from the old cloud for a multi-petabyte backfill is a large one-time cost; budget it.

   </details>

### Variants to practice

1. **Users can create end-to-end encrypted private albums: only the owner and chosen friends can decrypt, and the servers never see the content.**

   <details><summary>What changes</summary>

   The whole processing pipeline of 6.2 assumes the server can decode the original; now it cannot,
   so the decision that flips is where renditions are made: the uploader's device produces and
   encrypts the ladder itself, which roughly doubles photo upload bytes (the original plus ~500 KB
   of renditions, ~1 MB instead of 500 KB) and forces a short ladder for video because phones pay in
   battery and time. Server-side EXIF stripping, hash matching before publish and classifiers all
   become impossible, so abuse handling for these albums moves to user reports and metadata signals,
   a policy decision you must state rather than hide. Each album has a content key wrapped for every
   member's device key; removing a member means rotating the key for future uploads and accepting
   that past media they already decrypted is out of reach ([`security`](../security/)). The CDN
   still works, because ciphertext URLs are immutable, but cross-user dedupe and on-the-fly resizing
   disappear.

   </details>

2. **A new law requires deleted media to be unrecoverable everywhere, including warm EC tiers, CDN caches and backups, within 24 hours, with proof.**

   <details><summary>What changes</summary>

   Section 6.3 deletes physically and asynchronously (compaction, EC stripe rewrites, backup
   expiry), which can take weeks and is hard to prove. The decision that flips is crypto-shredding
   from an option to the foundation: every media item (or user) gets its own data key, wrapped by a
   key service, and deletion destroys the key, so every EC stripe and backup becomes unreadable at
   once. The key service is now the most critical store in the system: at ~170M new keys a day it
   holds about 62 billion keys after a year, its durability must exceed the 11 nines of the media it
   protects (losing a key is losing the photo), and origins fetch keys on every cache miss, about
   58k/s on average and 116k/s at peak for photos alone ([`security`](../security/) envelope
   encryption). CDN copies are plaintext, so deletions also purge by surrogate key (one tag per
   media id covering every rendition and segment), and the proof is a per-deletion audit record of
   key destruction and purge acknowledgements.

   </details>

3. **A regulator requires every photo and video to pass classifier review before it becomes visible, not after.**

   <details><summary>What changes</summary>

   Section 6.2 runs only cheap hash matching before publish and classifiers after it, precisely to
   keep the 3 s time to publish. GPUs are not the bottleneck: 150M photos plus 20M videos sampled at
   one frame per second is ~750M inferences a day, about 26k/s at peak: a few dozen GPUs at an
   assumed 1,000 images/s each. Humans are: a classifier blocks with some false-positive rate, and
   if 1% of 170M items a day need human review at 30 s each, that is ~14,000 reviewer-hours a day,
   about 1,800 reviewers on eight-hour shifts every day. The decision that flips is publish
   semantics: the media state machine gains `PENDING_REVIEW` with its own time-to-publish SLO, the
   threshold becomes a staffing and false-positive trade-off you tune explicitly, and the review
   queue needs priority by reach (a creator with 10M followers first) and fairness by language
   ([`reliability`](../reliability/) on queues and admission).

   </details>

4. **Forty percent of users are on 2G/3G links of about 200 kb/s with expensive data.**

   <details><summary>What changes</summary>

   The numbers of 6.1 turn hostile: a 22.5 MB video takes 15 minutes to upload at 200 kb/s, and at a
   2% per-minute drop rate a single stream succeeds only $0.98^{15} = 0.74$, or 74%, of the time, so
   the client must transcode to a low bitrate before uploading, not just resize photos. On the read
   side a 100 KB feed image takes 4 s, so the 300 ms p75 first-image SLO is meaningless; the
   decision that flips is the rendition ladder and the SLO definition: add very small renditions
   (tens of KB, low-bitrate video), ship a ~30-byte blurred placeholder in the metadata so the feed
   renders instantly, and set SLOs per network class. Prefetching flips from "next 3–5 images" to
   "only on Wi-Fi"; every byte saved by AVIF and efficient video codecs pays off more here than
   anywhere, and ISP-embedded caches in those countries (section 7) cut the long round trips of
   those networks ([`networking`](../networking/)).

   </details>

## 15. Real-world references

- **Instagram's early stack.** Instagram Engineering, *What Powers Instagram: Hundreds of
  Instances, Dozens of Technologies*, 2011: Django on AWS, PostgreSQL, Redis and Memcached, photos
  stored in Amazon S3 and served through a CDN, asynchronous work through a task queue.
- **Instagram IDs and sharding.** Instagram Engineering, *Sharding & IDs at Instagram*, 2011: IDs
  generated in PostgreSQL with time, logical shard and sequence bits; the scheme used for
  `media_id` here (case study in [`partitioning`](../partitioning/)).
- **Instagram's move to Facebook's data centers.** Instagram Engineering, 2014: the migration of
  Instagram's infrastructure, including its photo storage, from AWS into Facebook's data centers,
  first moving into AWS VPC to resolve address-space conflicts.
- **Facebook Haystack and f4.** Beaver et al., *Finding a Needle in Haystack: Facebook's Photo
  Storage*, OSDI 2010 (packed volumes, in-memory index, one disk I/O per read); Muralidhar et al.,
  *f4: Facebook's Warm BLOB Storage System*, OSDI 2014 (RS(10,4) and cross-datacenter XOR for warm
  BLOBs, effective replication ~2.1 instead of 3.6). Case studies in [`blob_storage`](../blob_storage/).
- **Instagram video encoding (2022).** Engineering at Meta, *Reducing Instagram's basic video
  compute time by 94 percent*, 2022: basic adaptive-bitrate encodings were consuming most video
  processing; repackaging frames from existing progressive encodings removed most of that cost
  and freed compute for advanced encodings of more watched videos.
- **Meta MSVP (2023).** Engineering at Meta, *MSVP is Meta's first video processing ASIC*, 2023:
  hardware transcoding for video-on-demand and live at Meta's scale.
- **Hash matching.** Microsoft PhotoDNA (2009); Meta, *Open-sourcing photo- and video-matching
  technology to make the internet safer* (PDQ and TMK+PDQF), 2019.
- **Amazon S3 and multipart uploads.** AWS documentation on multipart upload and presigned URLs;
  the S3 strong-consistency announcement (2020) discussed in [`blob_storage`](../blob_storage/).
