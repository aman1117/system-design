# Design YouTube/Netflix video streaming

> **Asked at:** Google (YouTube), Netflix, Meta, Amazon (Prime Video), short-video companies, Microsoft · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`blob_storage`](../blob_storage/), [`networking`](../networking/) (CDN), [`messaging`](../messaging/), [`caching`](../caching/), [`stream_processing`](../stream_processing/), [`reliability`](../reliability/), [`observability`](../observability/), [`estimation`](../estimation/)
> **Prerequisite reading:** [`blob_storage`](../blob_storage/) sections 10, 13 and 15 (multipart uploads, tiers, CDN and video), [`networking`](../networking/) section 12 (CDNs and the origin shield), [`messaging`](../messaging/) section 3 (visibility timeouts and DLQs)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

The trap is spending 30 minutes on the upload path. Upload is a few hundred Gbit/s; delivery is
100–200 **Tbit/s**. This is a CDN problem with a transcoding factory behind it, and every
big decision is about bytes on the wire per watched hour and compute per uploaded hour. You
design a YouTube-like user-generated service and say where Netflix differs.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: UGC or catalog, VOD or live, devices, what "fast" means | You pick the right problem: delivery, not CRUD |
| 5–10 | Estimates: watch hours → egress Tbit/s; uploads → PB/day and cores | You notice egress is ~280x ingest and say so |
| 10–15 | Resumable upload and playback APIs, data model | Signed, immutable, versioned segment URLs |
| 15–25 | Upload → transcode DAG → segments → CDN → player | Control plane and data plane separated |
| 25–40 | Deep dives: transcoding, ABR, CDN and long tail, view counting | Numbers behind each choice |
| 40–45 | Failures, SLOs (start time, rebuffering), cost, evolution | Cost levers and what not to build |

---

## 1. Clarify the problem

**Ask:** *UGC or licensed catalog?* (UGC means a huge unpredictable long tail and millions of
uploads a day; a catalog means predictable demand and push placement.) *VOD or live?* (Live
forbids batch transcoding; assume VOD.) *Devices?* (TVs, phones, browsers: several codecs and
DRM systems.) *What does fast mean?* (Video start time and rebuffering, not API latency.)

**Functional requirements**

1. Creators upload videos (up to 256 GB, resumable over flaky mobile links) with title and
   visibility (public, unlisted, private).
2. The system transcodes each video into an adaptive bitrate (ABR) ladder and publishes it.
3. Viewers play on any device with adaptive quality, seek, and resume where they left off.
4. View counts and creator analytics; thumbnails.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Video start time (VST) | p95 < 2 s, p50 < 1 s (95 and 50 of 100 starts are faster) | Abandonment rises with every second |
| Rebuffer ratio | < 0.5% of watch time | The quality metric viewers feel most |
| Playback availability | 99.99% (≈ 52 min/year) | Revenue path; must degrade, not fail |
| Upload/processing availability | 99.9% | Creators can retry; delay is acceptable |
| Durability of originals | 11 nines | A lost original cannot be re-created |
| Upload → playable (first rungs) | p95 < 1x duration for videos < 10 min | Creators expect minutes |
| Consistency | Privacy changes and takedowns effective < 5 min; counts eventual | Legal vs vanity metric |

**Out of scope (say it):** recommendations, comments, ads insertion, search, live (a follow-up),
DRM internals.

---

## 2. Back-of-the-envelope estimates

Assumptions (YouTube has publicly cited "over a billion hours watched daily" (2017) and "500 hours
uploaded every minute" (2019), so these are the right order of magnitude):
1B daily viewers × 60 min/day; average delivered bitrate 2 Mbit/s (mobile-heavy); average view
10 min; 500 hours uploaded per minute at 10 Mbit/s average source bitrate.

**Watch traffic (the dominant number)**

- Watch time: 1B × 60 min = 6 × 10¹⁰ min = **1B hours/day**.
- Bits: 1B h × 3,600 s × 2 × 10⁶ bit/s = 7.2 × 10¹⁸ bit/day = **900 PB/day** of egress.
- Average: 7.2 × 10¹⁸ ÷ 86,400 s (one day) = **83 Tbit/s**; evening peak 2x ≈ **170 Tbit/s**.
- Concurrent streams (Little's law): a billion viewer-hours spread over 24 clock hours are
  1B h ÷ 24 h = **42M** viewers at any moment on average, ~84M at peak.
- Cache servers: 170 Tbit/s ÷ 40 Gbit/s usable per server = 4,250; × 1.5 for imbalance and
  failures ≈ **6,500 servers** over hundreds of sites.

**Request rates**

- Starts: 60 ÷ 10 = 6 views/user/day → 6B ÷ 86,400 = **69k/s**, peak 3x ≈ **210k/s** (playback API;
  starts are spikier than bytes because a big publish or a match kick-off starts millions at once).
- Segment GETs, 4 s segments: 900 per watched hour × 1B h = 9 × 10¹¹/day ÷ 86,400 = **10.4M/s**,
  ~21M/s at peak, all at the CDN.
- QoE heartbeats every 30 s: 42M ÷ 30 = **1.4M events/s** (2.8M at peak).

**Upload, storage, compute**

- Uploads: 500 h/min × 1,440 = **720,000 h/day**; at 10 min each, 4.3M videos/day (50/s).
- Originals: 720,000 × 3,600 s × 10 Mbit/s ÷ 8 = 2.6 × 10⁹ s × 1.25 MB/s = **3.2 PB/day**;
  ingest 3.2 × 10¹⁵ × 8 ÷ 86,400 ≈ **300 Gbit/s**, i.e. delivery is **~280x** ingest.
- Ladder, H.264: 0.1 + 0.3 + 0.7 + 1.2 + 2.5 + 5 Mbit/s (144p…1080p) ≈ 10 Mbit/s = 1.0x the
  source, encoded for every upload. A second codec (VP9/AV1) at ~0.6x ≈ 6 Mbit/s (published
  AV1-vs-H.264 savings range ~30–50% at equal quality; section 11 uses a conservative 30%) is
  **popularity-gated** like its compute (section 11's break-even): assume ~2% of uploaded hours
  ever qualify, $0.6 \times 3.2 \times 0.02 \approx 0.04$ PB/day.
- Renditions: 3.2 + 0.04 ≈ **3.2 PB/day**; with originals 6.4 PB/day ≈ **2.35 EB/year** logical, 3.3
  EB raw with RS(10,4) (10 data + 4 repair pieces = 1.4x), 7.0 EB with 3x replication. (An eager
  second codec would make it 8.4 PB/day, 3.1 EB/year: the gate saves a quarter of all storage.)
- Metadata: 4.3M × 365 = 1.6B videos/year × 2 KB ≈ **3.2 TB/year**: tiny.
- Transcoding (assumption: ~10 core-seconds per second of source for a full H.264 ladder; AV1
  costs several times more): 2.6 × 10⁹ s × 10 = 2.6 × 10¹⁰ core-s/day ÷ 86,400 ≈ **300,000
  cores busy on average**.

**So what**

1. Delivery is ~280x ingest: hit ratio, ISP-embedded caches and codec efficiency decide cost and
   quality. Each 1% of hit ratio at peak is 1.7 Tbit/s of backbone traffic.
2. Storage grows by exabytes a year, and after the popularity gate it splits in half: renditions
   are 3.24 of 6.44 PB/day (prunable for videos nobody watches, re-encoded on demand) and the other
   half is originals, which should go to a cold tier.
3. Transcoding is a 300k-core batch factory: durable queue, priorities, cost-aware codecs.
4. Metadata (TB) and the playback API (210k QPS of cacheable reads) are ordinary problems.
5. 1.4M heartbeats/s and view counts go through a log and stream aggregation, never row updates.

---

## 3. API design

**Resumable upload** (the protocol of [`blob_storage`](../blob_storage/) section 10 and
`object_store.hpp`'s multipart upload):

```http
POST /v1/uploads
Authorization: Bearer <creator token>
Idempotency-Key: 6f1c0d2e-...
{ "filename": "trip.mov", "size_bytes": 4294967296, "sha256": "9b7e...",
  "title": "Alps 2026", "visibility": "private" }

201 Created
{ "upload_id": "up_8Zk2", "video_id": "v_2fPq9a", "part_size": 16777216, "parts": 256,
  "expires_at": "2026-11-19T18:00:00Z" }
```

- `GET /v1/uploads/up_8Zk2/parts?from=1&count=64` returns presigned `PUT` URLs; the client sends
  16 MiB parts, 4 in parallel, each with `Content-MD5`. After a crash, `GET /v1/uploads/up_8Zk2`
  lists stored parts and the client resumes.
- **Part size scales with the file.** S3-style multipart allows at most 10,000 parts (5 MiB to
  5 GiB each; 1 MiB = 1,048,576 bytes, 5% more than 1 MB), so the server picks
  `part_size = max(16 MiB, next power of two ≥ size / 10,000)`: a 256 GB upload at 16 MiB would be
  ~15,300 parts (16,384 for 256 GiB), over the cap, so it gets 32 MiB parts (~7,600 parts, 8,192
  for 256 GiB).
- `POST /v1/uploads/up_8Zk2:complete {"parts":[{"n":1,"etag":"..."}, ...]}` → `202`
  `{"video_id":"v_2fPq9a","state":"processing"}`. Completing twice is a no-op.

**Playback** (the only hot control-plane call):

```http
GET /v1/videos/v_2fPq9a/playback?device=android_tv&codecs=av1,h264&drm=widevine
200 OK   Cache-Control: private, max-age=60
{ "video_id": "v_2fPq9a",
  "manifest_urls": [
    "https://isp-edge-17.cdn.example/v/v_2fPq9a/l7/master.m3u8?exp=1763500000&sig=Q1x...",
    "https://edge-b.cdn2.example/v/v_2fPq9a/l7/master.m3u8?exp=1763500000&sig=Hh3..." ],
  "license_url": "https://drm.example/widevine/v_2fPq9a",
  "resume_position_ms": 734000, "start_rendition_hint": "h264_480p" }
```

URLs are ordered by the steering service (best edge first, a second CDN as fallback), signed with
a short expiry, and carry the ladder version (`l7`): a re-encode gets new URLs instead of a purge.
Segments are immutable: `/v/v_2fPq9a/l7/av1_1080p/seg_000184.m4s`,
`Cache-Control: max-age=31536000, immutable`. The edge **validates the token and strips it from
the cache key** (token in a cookie, a path prefix the CDN is configured to ignore, or a query
parameter excluded from the key): if every session's signature were part of the key, each viewer
would get a private copy and the hit ratio would collapse to zero. A long movie outlives a short
token, so the player refreshes it through the playback API (which re-checks `state`).

**Others:** `PATCH /v1/videos/{id}` with `If-Match` ([`api_design`](../api_design/)),
`POST /v1/events:batch` (beacons every 30 s). Token-bucket limits on uploads per channel and
playback per device ([`reliability`](../reliability/)); `403` private, `410` removed, `429`.

---

## 4. Data model and storage choice

| Data | Store | Why |
|---|---|---|
| Video metadata, renditions | Sharded relational (Vitess/Spanner-style), key `video_id` | Small, transactional state machine, secondary indexes |
| Transcode tasks | Orchestrator DB + work queue | Leases, retries, DAG state |
| Watch progress | Wide-column KV, partition `user_id`, clustering `video_id` | 84M streams ÷ 60 s ≈ 1.4M writes/s at peak, single-partition reads |
| Originals, segments, manifests | Object store, erasure coded | Exabytes, immutable |
| Beacons, view events | Log → stream processor → counters | 1.4M events/s, replay, exactly-once |

```sql
CREATE TABLE videos (
  video_id BIGINT PRIMARY KEY,                -- 64-bit Snowflake-style
  channel_id BIGINT NOT NULL,
  title VARCHAR(200), description TEXT,
  visibility ENUM('public','unlisted','private') NOT NULL,
  state ENUM('uploading','processing','ready','failed','blocked','deleted') NOT NULL,
  duration_ms INT, source_key VARCHAR(256), source_sha256 BINARY(32),
  ladder_version INT NOT NULL DEFAULT 1, created_at TIMESTAMP, published_at TIMESTAMP,
  row_version BIGINT NOT NULL                 -- ETag for optimistic concurrency
);
CREATE INDEX by_channel ON videos (channel_id, published_at DESC);  -- global, async is fine

CREATE TABLE renditions (                     -- interleaved with videos: same shard
  video_id BIGINT, ladder_version INT, rendition_id VARCHAR(32),     -- 'av1_1080p'
  codec VARCHAR(8), height INT, bitrate_kbps INT, segment_ms INT, segment_count INT,
  blob_prefix VARCHAR(256), tier ENUM('hot','warm','cold','pruned'),
  PRIMARY KEY (video_id, ladder_version, rendition_id)
);

CREATE TABLE transcode_tasks (
  video_id BIGINT, task_id VARCHAR(64),       -- 'encode/h264_720p/chunk_0012'
  state ENUM('pending','leased','done','failed'), attempt INT,
  lease_owner VARCHAR(64), lease_expires_at TIMESTAMP, output_key VARCHAR(256),
  PRIMARY KEY (video_id, task_id)
);
```

```text
watch_state  row user_id#video_id -> position_ms, updated_at_ms, device
view_counts  row video_id         -> total, last_window_end   (written only by the stream job)
objects      orig/{video_id}/source                      cold tier, RS-coded, 2 regions
             v/{video_id}/l{ladder}/{rendition}/init.mp4, seg_{n}.m4s, playlist.m3u8
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Playback: video + renditions | 210k/s, mostly cache hits | `video_id` | Metadata cache → SQL shard |
| Segment fetch | 21M/s | immutable URL | CDN → shield → object store |
| Channel page | ~10k/s | `(channel_id, published_at)` | Secondary index |
| Resume position read / write | 210k/s / 1.4M/s (one write per stream per 60 s) | `user_id#video_id` | Wide-column |
| Task claim/complete | 50 videos/s × ~65 tasks × ~3 ops (claim, extend, complete) ≈ 10k/s, ~30k/s peak | `(video_id, task_id)` | Orchestrator DB + queue |

Sharding by `video_id` keeps a video and its renditions together (publish is one transaction).
A viral video is a hot *read* key, absorbed by the metadata cache and the CDN.

---

## 5. High-level design

```mermaid
flowchart LR
    Creator["Creator app"] -->|"resumable parts"| UploadAPI["Upload API"]
    UploadAPI --> Raw["Raw bucket<br/>originals, RS-coded"]
    UploadAPI --> Meta["Video metadata DB<br/>sharded by video_id"]
    UploadAPI -->|"outbox"| Log["Event log<br/>video.uploaded"]
    Log --> Orch["Transcode orchestrator<br/>DAG per video"]
    Log --> Safety["Moderation and<br/>fingerprinting"]
    Orch --> TQ["Task queues<br/>by priority"]
    TQ --> Workers["Encoder pools<br/>CPU, GPU, ASIC"]
    Workers --> Rend["Renditions bucket<br/>segments, manifests"]
    Orch -->|"publish"| Meta
    Viewer["Player"] --> PlayAPI["Playback API"]
    PlayAPI --> MetaCache["Metadata cache"]
    MetaCache --> Meta
    PlayAPI --> Steer["Steering service"]
    Viewer -->|"segments"| Edge["ISP-embedded and<br/>edge caches"]
    Edge --> Shield["Regional origin shield"]
    Shield --> Rend
    Viewer -->|"QoE beacons"| ALog["Analytics log"]
    ALog --> Stream["Stream jobs<br/>views, QoE"]
    Stream --> Counts["Counters and<br/>QoE store"]
```

- **Upload API** hands out presigned part URLs; bytes never cross API servers. On `complete` it
  sets `state=processing` and writes `video.uploaded` through a transactional outbox
  ([`messaging`](../messaging/) section 12, `outbox.hpp`): a committed upload is never forgotten.
- **Orchestrator** expands a per-video DAG (probe → split → encode chunk × rung → package →
  publish) onto work queues with visibility timeouts and a DLQ (`messaging/work_queue.hpp`).
- **Moderation** consumes the same event; `state=blocked` is honoured by playback at once.
- **Playback API** authorizes, reads cached metadata, asks **steering** for the best edges for
  this client's ISP, returns signed URLs. Edge misses go to a regional **origin shield** that
  collapses concurrent misses, then to the bucket.

**Critical path 1: upload to playable**

```mermaid
sequenceDiagram
    participant C as Creator app
    participant U as Upload API
    participant B as Raw bucket
    participant O as Orchestrator
    participant W as Encoders
    participant M as Metadata DB
    C->>U: POST /uploads with Idempotency-Key
    U->>M: insert video, state uploading
    U-->>C: upload_id, part size
    loop 256 parts, 4 in parallel
        C->>B: PUT part n with Content-MD5
    end
    C->>U: complete with part ETags
    U->>M: state processing plus outbox row, one txn
    U-->>O: video.uploaded via outbox relay
    O->>W: probe, split at keyframes into 60 s chunks
    par fast rungs first
        W->>W: encode 360p and 720p H.264 per chunk
    and expensive rungs later
        W->>W: 1080p, then AV1 only if popular
    end
    W-->>O: outputs at deterministic keys
    O->>M: insert renditions, state ready
    O-->>C: notify, video is live
```

**Critical path 2: playback start (the 2-second budget)**

```mermaid
sequenceDiagram
    participant P as Player
    participant A as Playback API
    participant S as Steering
    participant E as Edge cache
    participant H as Origin shield
    P->>A: GET playback with device and codecs
    A->>S: rank edges for client IP and ISP
    S-->>A: edge list
    A-->>P: signed manifest URLs, resume position
    P->>E: GET master and media playlists
    E-->>P: playlists, cache hit
    P->>E: GET init and first 480p segment at resume point
    alt edge miss
        E->>H: fetch segment
        H-->>E: segment, concurrent misses collapsed
    end
    E-->>P: segment
    P->>P: play, then ABR ramps up segment by segment
```

Warm connection, 40 ms RTT: playback API 1 RTT + 30 ms = 70 ms; playlists 2 RTT = 80 ms; init +
first 480p segment (4 s × 1.2 Mbit/s = 0.6 MB) at 10 Mbit/s = 480 ms + 1 RTT; decoder ~100 ms; total
≈ 0.8 s. A cold connection adds DNS + TCP + TLS 1.3 ≈ 3 RTT = 120 ms
(`networking/request_timeline.hpp`). Now check the **p95**, which is what the SLO constrains: a p95
mobile viewer has ~3 Mbit/s and ~100 ms RTT, so the same 0.6 MB segment takes 1.6 s, plus API 130 ms +
playlists 200 ms + cold handshake 300 ms + segment RTT 100 ms + decode 100 ms ≈ **2.4 s: the budget
is blown**, and no server optimization fixes it, because the dominant term is first-segment bytes ÷
client throughput. The fixes are on that term: start at a rung chosen per network (360p at 0.7
Mbit/s is 0.35 MB, 0.9 s on that link), a shorter first segment (2 s), and prefetching the playback
response and first segment when a thumbnail scrolls into view (hides API + playlists). With 360p and
prefetch the p95 drops to 0.9 s + handshake 0.3 s + RTT 0.1 s + decode 0.1 s ≈ 1.4 s.

---

## 6. Deep dives

### 6.1 The transcoding pipeline at 300,000 cores

A 1-hour upload costs 3,600 × 10 = 36,000 core-seconds per H.264 ladder: on one 32-core machine
at least 1,125 s ≈ 19 min (worse in practice, encoders scale poorly past a few threads), and a
crash restarts from zero.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Whole file per worker | One task encodes the whole ladder | Simple, best compression | Minutes to hours; crash loses all; stragglers | Small catalogs |
| Split, encode chunks in parallel, stitch | Cut at keyframes into ~60 s chunks; tasks = chunks × rungs | Wall time ≈ one chunk; retry costs one chunk | Boundary quality, split/stitch I/O | UGC at scale |
| Process while uploading | Encode parts as they arrive (Facebook SVE) | Playable seconds after upload | Complex; wasted work on abandoned uploads | Latency-critical social video |
| Per-title / per-shot | Analyse complexity, pick ladder per title or shot | Fewer bits at equal quality | Extra analysis compute | Popular content |

**Choice:** split-and-stitch with a prioritized DAG; per-title only for videos that become popular.
The 1-hour video becomes 60 chunks × 6 rungs = 360 tasks of ~100 core-s each on average: ~1–2 min
wall time. The rungs are not equal: 1080p has 2.07 M of the 3.77 M pixels per frame over all six
rungs, ~55%, so 36,000 × 0.55 ÷ 60 chunks ≈ 330 core-s per chunk. With enough machines the job ends
when its longest task ends, so the 1080p tasks are the critical path; give them 4 threads or 30 s
chunks.

- **Aligned keyframes.** A closed GOP at every 4 s boundary in *every* rung, so players switch
  rungs between segments and chunks concatenate cleanly.
- **Idempotent outputs.** A task writes `v/{id}/l{n}/{rung}/chunk_{i}.mp4`; a retry overwrites the
  same key, so the at-least-once queue (visibility timeout ≈ 3x p99 task time) is safe.
- **Poison videos.** Malformed files crash the decoder: after 3 receives, DLQ, video `failed`,
  creator told why (`work_queue.hpp`, `max_receives`).
- **Priorities.** *Fast rungs* (360p/720p H.264, ~30% of the pixels to encode) for every upload;
  *full ladder*; *efficiency re-encodes* (AV1, per-title) for popular videos on preemptible capacity.
  At this scale encoding hardware pays: YouTube built a transcoding ASIC, the VCU (section 15).

### 6.2 Adaptive bitrate: segments and the player's algorithm

Bandwidth on a phone varies 10x within a minute; the player picks a rung per segment.
**Segment length:** 2 s starts fastest and adapts best but means 1,800 requests per hour and
worse compression (a keyframe every 2 s); 6–10 s compresses best but downloads slowly at start
and rebuffers long on a drop; 4 s (900 requests/hour, 0.6 MB first segment at 480p) is the usual
compromise.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Throughput-based | Highest rung below ~0.8x measured throughput | Simple | Noisy estimates, oscillation | Baseline |
| Buffer-based (BBA) | Map buffer level to rung | Few rebuffers, stable (Netflix study, SIGCOMM 2014) | Slow ramp-up at start | Long-form VOD |
| Hybrid / MPC | Optimize a QoE objective over the next few segments: their quality, minus penalties for stalls and for switching rungs | Best measured QoE in studies | Tuning, device CPU | Modern default |
| Learned (Pensieve) | RL policy trained on network traces | Adapts to networks | Hard to debug and generalize | A/B-tested research |

**Choice:** 4 s CMAF (fragmented MP4) segments, packaged once and described by both HLS and DASH
manifests (one copy of the bytes for all players); hybrid ABR; start at 480p (or a rung learned
per network), ramp up once the buffer passes ~10 s. Ladders are per title: no rungs above the
source resolution or rungs that add no visible quality.

### 6.3 Delivery: CDN hierarchy, the long tail and storage tiers

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Commercial pull CDN | Rent edges, cache on miss | No capex, fast start | Per-GB price at 27 EB/month, limited control | Early stage, overflow, second CDN |
| Own PoPs + regional shields | Pull-through caches at IXPs, tiered | Control, cost at scale | Capex, ops, peering | Large UGC |
| ISP-embedded caches + push | Appliances in ISPs filled off-peak (Netflix Open Connect) | Bytes stay inside the ISP | Needs predictable demand | Catalogs; the popular head of UGC |
| Peer-to-peer assist | Viewers share segments | Origin offload | NAT, battery, privacy, unpredictable | Some live events, not default |

**Choice:** ISP-embedded caches (pull for UGC plus overnight push of the predicted head), edge PoPs,
a few regional origin shields, and a commercial CDN for overflow and failover. From
[`networking`](../networking/) section 12 (`cdn.hpp`): a cache that sees requests for an object at
rate $\lambda$ and keeps a copy for a time $T$ hits with ratio $\lambda T / (1 + \lambda T)$. One
request a minute with $T$ = 60 s gives 1/2; the same viewers spread over 10 caches give each only
0.1/1.1 = 0.09. More caches means lower $\lambda$ per cache and lower hit ratio, so the **shield**
is what keeps the bucket at about one fetch per object per TTL. Origin load is $(1 - h)$ of traffic:
at 170 Tbit/s, 95% leaves 8.5 Tbit/s for the shields, 99% leaves 1.7 Tbit/s.

**Viral new video.** Thousands of edges miss on the same first segments at once. Request
collapsing (single-flight, [`caching`](../caching/) section 9) at edges and shields turns that
into one bucket read per segment per shield; pre-warm shields when a big channel publishes.

**The long tail in storage.** One hour of video: source 10 Mbit/s = 4.5 GB; full H.264 ladder
10 Mbit/s = 4.5 GB (the AV1 copy, +2.7 GB, exists only for the popular head); pruned ladder (360p +
720p H.264 = 3.2 Mbit/s) = 1.44 GB. Pruning the 80% of videos below a view threshold after 90 days
cuts H.264 renditions by 0.8 × (1 − 1.44 ÷ 4.5) = **54%**. A
request for a pruned rung plays 720p while a job re-creates the rung if demand persists.
Originals move to a cold erasure-coded tier after processing (lifecycle rules,
[`blob_storage`](../blob_storage/) section 13).

### 6.4 View counts and QoE analytics at 1.4M events/s

A viral video at 1M views/minute is 16,700 increments/s on one row, plus bots and duplicate
beacons from retries.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Row increment per view | `UPDATE ... SET n = n + 1` | Exact, simple | Hot row, no dedupe | Tiny scale |
| Sharded counters | N sub-rows, sum on read | Spreads writes | Read fan-out, no fraud filtering | Medium scale |
| Stream aggregation | Log → keyed windowed counts → one write per video per window | Constant write rate, dedupe, fraud rules, replay | Seconds of delay | **Default at scale** |
| Sketches | HyperLogLog uniques, count-min top-k | Tiny memory | Approximate | Uniques, trending ([`probabilistic`](../probabilistic/)) |

**Choice:** beacons carry `(view_id, video_id, viewer, position, ts)`; the stream job dedupes by
`view_id`, counts a view after a minimum watch time, applies fraud rules, and aggregates in 10 s
event-time windows; checkpointed state plus idempotent sinks give exactly-once counts
([`stream_processing`](../stream_processing/), `checkpoint.hpp`). The viral video costs 0.1
writes/s instead of 16,700.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x watch time | Edge and peering capacity at peak; shield-to-edge backbone | More ISP caches, push the head off-peak, AV1 for popular titles, second CDN |
| 10x uploads (short-form) | Transcode fleet; small objects; metadata writes | Fast rungs only by default, accelerators, packing small objects (Haystack, [`blob_storage`](../blob_storage/) section 12), more shards |
| 100x uploads | Storage growth dominates the budget | Aggressive pruning, colder tiers, delete abandoned uploads |

**Multi-region.** Segments are already global via the CDN. Metadata writes go to the channel's
home region; playback reads use regional replicas and caches (60 s TTL plus invalidation events
for `state` and `visibility`); originals live in 2 regions. Transcoding is region-agnostic batch:
run it where capacity is cheap.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Edge site or ISP cache down | Health checks, QoE drop per ISP | Steering moves clients; player retries the next manifest URL | Seconds of rebuffering |
| Shield region down | Shield errors | Edges fail over to another shield; bucket in 2 regions | Slower cold misses |
| Playback API overload | SLO burn, 5xx | Shed non-playback calls; static stability: edges keep serving signed URLs | New starts slower; playing sessions fine |
| Metadata shard down | Errors, replica lag | Fail over; serve playback from cache read-only | Uploads delayed on that shard |
| Encoder crash / poison file | Lease expiry, receive count | Retry the chunk; DLQ after 3; mark failed | Delay or explicit failure |
| Upload spike, transcode backlog | Queue age SLO | Fast rungs only; borrow batch capacity; defer re-encodes | Fewer rungs for a while |
| Bad encoder release | Decode-and-compare on canary corpus | Canary per version, rollback, re-encode by version tag | Artifacts until re-encoded |
| Beacon pipeline lag | Consumer lag | Nothing on the playback path depends on it | Stale counts |

The rule: **playback never depends on upload, transcode or analytics**. A playing session needs
only the CDN; a new start needs the playback API and the CDN.

---

## 9. Security, privacy and abuse

- **Access to bytes.** Signed URLs, short expiry, scoped to video and ladder version; licensed
  content adds DRM (Widevine, FairPlay, PlayReady) with entitlement checked by the license server.
- **Takedowns.** The playback API stops issuing URLs; signatures expire within their TTL; legal
  takedowns add a CDN purge by tag and DRM key revocation. Short TTLs, not purging billions of
  URLs, meet "< 5 min".
- **Untrusted input.** Decoders parsing uploads are an attack surface: sandbox them, no network.
- **Content safety and copyright.** Fingerprint matching against reference files (YouTube's
  Content ID is the known example), hash matching for known illegal content, classifiers plus
  human review on `video.uploaded`; high-confidence matches block publication.
- **Abuse and privacy.** View fraud filtered in the stream job; scraping limited by signatures and
  rate limits; watch history is personal data, deletable by `user_id` partition.

---

## 10. Observability and SLOs

| SLI | SLO | Source |
|---|---|---|
| Video start time | p95 < 2 s, p50 < 1 s | Player beacons |
| Start failures | < 0.2% of attempts | Player beacons |
| Rebuffer ratio | < 0.5% of watch time | Player beacons |
| Playback API availability | 99.99% | Server metrics |
| Upload → first rungs playable | p95 < 1x duration (< 10 min videos) | Orchestrator |
| Edge byte hit ratio | > 95% | CDN logs |

Client metrics are the truth (servers cannot see a rebuffer). Slice by ISP, region, device, CDN,
player and encoder version: most incidents are one ISP or one release. Merge percentiles with
sketches (`observability/sketches.hpp`), never average p95s: nine ISPs at 1 s and one at 10 s average
to 1.9 s, while 1 viewer in 10 is on the slow one. Alert on multiwindow burn rates (errors now ÷
errors the SLO allows, `observability/slo.hpp`).

---

## 11. Cost

Prices are labelled assumptions; real contracts vary widely.

| Item | Arithmetic | Monthly |
|---|---|---|
| Egress, commercial CDN at assumed \$0.005/GB (huge commit) | 900 PB/day × 30 = 2.7 × 10¹⁰ GB × \$0.005 | ≈ \$135M |
| Egress, own CDN at assumed all-in \$0.001/GB | 2.7 × 10¹⁰ GB × \$0.001 | ≈ \$27M |
| Storage after year 1, full H.264 ladder, AV1 for the head | 2.35 EB × 1.4 = 3.3M TB raw × assumed \$5/TB-month | ≈ \$16M, **+\$16M every year** |
| Same with tail pruning | renditions 3.2 → 1.5 PB/day (H.264 × 0.46 + head AV1); 4.7 PB/day → 1.7 EB/yr × 1.4 = 2.4M TB × \$5 | ≈ \$12M, +\$12M every year |
| Transcoding | 300k cores × assumed \$0.02/core-hour × 730 h (the price used throughout) | ≈ \$4.4M |
| Metadata, APIs, analytics | Hundreds of servers | ≈ \$1–3M |

**Which line is largest depends on who owns the CDN.** On a rented CDN egress (\$135M) dwarfs
everything for years. On an owned CDN (\$27M) storage is the line that *compounds*: every year adds
another ~\$16M/month (eager H.264 ladder) or ~\$12M (pruned), so storage overtakes egress within
~2 years (\$33M after year 2) or ~3 years with pruning (\$36M). Hence the two levers below:
bits per watched hour for egress, popularity-gated renditions and pruning for storage.

**The lever is bits per watched hour**: egress dwarfs everything on a rented CDN. A
newer codec saves on the order of 30% of bits but costs several times the encode compute.
Break-even per video (assumed numbers): extra AV1 encode 3,600 s × ~50 core-s/s = 50 core-hours ×
\$0.02 = **\$1 per hour of video**; saving per watched hour 0.9 GB × 30% × \$0.001/GB =
**\$0.00027**; break-even \$1 ÷ \$0.00027 ≈ **3,700 watched hours**. So re-encode once a video
crosses a few thousand watch hours, never for the long tail. The same arithmetic justifies
per-title encoding for the head and encoding hardware fleet-wide.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Upload, transcode, play | Defines VST and rebuffer ratio as SLIs; control vs data plane | Frames it as bits per watched hour and cores per uploaded hour; asks UGC vs catalog because it flips push vs pull |
| Data & storage | Videos in S3, metadata in a DB | Versioned immutable segments, erasure-coded originals, tiers | Lifecycle by popularity: prune rungs, re-create on demand, quantifies the 54% saving |
| Scaling | "Use a CDN" | Shield, request collapsing, hit-ratio math, chunk-parallel encoding | ISP-embedded caches and peering; codec choice by popularity with a break-even |
| Failure handling | Retries | Leases, idempotent chunk outputs, DLQ for poison files, multi-CDN failover | Static stability (playing depends only on the CDN); encoder canaries with decode-and-compare |
| Cost / operability | "Egress is expensive" | Computes egress \$/month | Owns the model: egress ≫ storage ≫ transcode on a rented CDN, storage overtaking an owned CDN's egress within ~2 years, and which knob moves which line |
| Evolution | "Add live later" | Explains live and short-form changes | Sequencing: rent CDN → own ISP caches when volume justifies → encoding hardware past a fleet threshold |

**Principal-only insights**

- **The real question is "where do the bytes go?"** ~300 Gbit/s in, ~170 Tbit/s out at peak.
  Design time spent elsewhere is misallocated.
- **Encode effort should follow popularity.** Encoding is paid once per video, delivery once per
  view; the break-even (thousands of watch hours) decides who gets expensive codecs, per-title
  ladders and push placement. Uniform policies are either too expensive or too poor.
- **Immutability is the consistency model.** Versioned URLs make segments cacheable forever and
  turn "invalidate the CDN" into "issue new URLs"; short-lived signatures handle privacy. Only
  small metadata rows are mutable.
- **Build vs rent is a volume decision with a migration path.** Start on commercial CDNs, measure
  bytes per ISP, place your own caches where traffic concentrates, keep a second CDN forever.
- **Do not build** a codec, a DRM system or P2P delivery for VOD; do build orchestration, ladder
  policy and steering, because they encode your cost model.
- **Start time is a client-throughput problem, not a server-latency problem.** At the p95 link
  (~3 Mbit/s) the first segment's bytes are ~1.6 s of a ~2.4 s start (section 5); shaving 20 ms off
  the playback API is invisible, while choosing the start rung per (ISP, device) or shortening the
  first segment moves p95 by ~1 s. A principal names the dominant term before optimizing.
- **The CDN is a control loop, not a box.** QoE beacons → per-(ISP, CDN) scores → steering weights →
  manifests is a feedback system with a delay of minutes: it can oscillate (all traffic flips to the
  "better" CDN, which then degrades) and needs damping (move only part of the way to the new target
  each time, because the measurements are minutes old), caps per CDN and commit-aware cost terms.
  Ownership follows: one team owns steering policy end to end, including the contracts.

---

## 13. Common mistakes and red flags

- Video bytes through application servers; one MP4 per video with no ABR.
- Segments not keyframe-aligned across rungs; mutable segment URLs purged on every change.
- One "transcoding service" box with no queue, leases, retries or priorities.
- A row increment per view; private videos behind unsigned public URLs.
- Estimating storage but not egress (missing the ~280x).
- Playback depending on analytics or transcoding; one CDN with no failover.

---

## 14. Follow-up questions

1. How would you add live streaming?
   <details><summary>Answer</summary>

   Ingest over RTMP/SRT (or WebRTC) to a regional ingest server; a real-time encoder per stream
   (no chunk-parallel batch: it must keep up with the wall clock); 1–2 s segments or LL-HLS/LL-DASH
   partial segments. The media playlist changes every segment, so it gets a ~1 s TTL while
   segments stay immutable. Latency is a few seconds with low-latency modes vs tens of seconds
   with classic 6 s segments. Redundant ingest and encoders per stream; DVR = keep old segments.

   </details>

2. A creator with 50M subscribers publishes. What happens in the first five minutes?
   <details><summary>Answer</summary>

   A spike of starts on one video: the playback API sees a hot key (served from the metadata
   cache); every edge misses the same first segments. Request collapsing at edges and shields
   makes it one bucket read per segment per shield. Pre-warm shields at publish for big channels,
   publish only after the fast rungs exist, and jitter notifications over a minute.

   </details>

3. A video must disappear everywhere within minutes. How?
   <details><summary>Answer</summary>

   Set `state=blocked` and invalidate the metadata cache: new playback calls get `410`. Signed
   URLs expire within their short TTL; for legal takedowns also purge by tag `video:{id}` at the
   CDN, and revoke DRM keys so cached copies are useless. Then delete renditions and, per policy,
   the original.

   </details>

4. How does seeking work?
   <details><summary>Answer</summary>

   The media playlist lists every segment and its duration; the player fetches the segment
   containing the target time (each starts with a keyframe). Seek latency ≈ one segment fetch
   plus decode; shorter segments reduce it. Scrub thumbnails come from a sprite-sheet track
   fetched once.

   </details>

5. How do you keep "resume where I left off" consistent across devices?
   <details><summary>Answer</summary>

   `(user_id, video_id) → position, updated_at` in a wide-column store, written on pause, exit
   and every 60 s. Last-writer-wins on `updated_at` (bounded against client clock skew); losing a
   few seconds is acceptable, so no synchronous cross-region replication. The playback response
   returns it, so it costs no extra round trip.

   </details>

6. You use two CDNs. Which client goes where?
   <details><summary>Answer</summary>

   Steer by measured QoE per (ISP, region, CDN): the playback API returns an ordered URL list, the
   player reports start time and throughput per CDN, a controller shifts weights toward the better
   CDN within cost commitments, and players fail over mid-session on errors. DNS steering is
   coarser (resolver location, TTL lag); manifest-level steering is per session.

   </details>

7. How would you cut transcoding cost by 5x?
   <details><summary>Answer</summary>

   Encode only fast rungs eagerly, the rest on popularity; skip rungs above source resolution;
   move H.264 to GPUs/ASICs (much better throughput per watt); run deferred work on preemptible
   capacity; drop rungs per-title analysis says are invisible. Most uploads get few views, so most
   eager full-ladder spend is wasted.

   </details>

8. How do you detect that a new encoder release made video worse?
   <details><summary>Answer</summary>

   Canary the version on a fixed reference corpus and a slice of uploads; compare objective
   quality (VMAF/PSNR) at equal bitrate and decode every output to catch corruption. Tag
   renditions with the encoder version so bad output can be found and re-encoded. Online, watch
   QoE by encoder version.

   </details>

9. When would you copy Netflix instead of YouTube?
   <details><summary>Answer</summary>

   When the catalog is small, licensed and predictable: encode each title expensively once
   (per-shot optimization, several codecs) and push files to ISP-embedded appliances off-peak so
   peak traffic is served from inside ISPs. With UGC, the long tail and upload rate make eager
   expensive encoding and full push uneconomic: pull caches plus push for the predicted head.

   </details>

### Variants to practice

1. **The product becomes short-form vertical video: 15–60 s clips, 100x the uploads, and the next clip
   must start within 300 ms of a swipe.**

   <details><summary>What changes</summary>

   Section 5 shows the p95 start is ~1.4 s even with prefetch, dominated by first-segment bytes over
   client throughput, so 300 ms is reachable only if the bytes are already on the device: the player
   prefetches the first ~1 s of the next 2–3 clips while the current one plays (~90 KB each at 360p
   and 0.7 Mbit/s), which means the feed decides what comes next before the swipe. Prefetch is
   wasted on clips skipped unseen, so it is a measured fraction of egress. Split-and-stitch (6.1) is
   pointless for a 30 s clip: one task per rung, fast rungs only until a clip shows traction
   (section 7). 100x uploads of small renditions create the small-object problem, so segments are
   packed into larger files and served by range requests ([`blob_storage`](../blob_storage/) section
   12).

   </details>

2. **Videos up to 1 hour long must be playable within 10 s of the upload completing (a news
   organisation's uploads).**

   <details><summary>What changes</summary>

   Split-and-stitch leaves ~1–2 minutes of wall time after `complete` (6.1), so the flip is to
   process while uploading, the Facebook SVE row: encode each chunk as soon as its bytes arrive,
   leaving only the last chunk for after completion. That requires parts to arrive in order, at
   least as a contiguous prefix, instead of 4 arbitrary parts in parallel, and chunk boundaries cut
   at keyframes found in the bytes so far. Keep the tail chunk short: at ~3 core-seconds per second
   of source for the fast rungs (30% of the 10 core-s ladder), a 10 s tail chunk is ~30 core-s.
   Encoders scale poorly past a few threads (6.1), so parallelize across tasks, not threads: cut
   the tail at its 4 s segment boundaries into 3 pieces × 2 fast rungs = 6 tasks; the largest
   (720p, ~80% of the fast-rung pixels) is ~10 core-s, ~3.6 s on 4 threads at 70% efficiency.
   Publish with the fast rungs and add the rest later. The cost is encoding
   work on uploads abandoned halfway, which is why this is a per-channel option on the same leased
   task queues ([`messaging`](../messaging/) section 3), not the default.

   </details>

3. **Every title must be DRM-protected, with per-country licensing windows that open and close daily.**

   <details><summary>What changes</summary>

   Rights become a playback-time check: the playback API evaluates `(title, country, now)` against a
   rights table cached with invalidations, and signed URLs and DRM licenses carry short expiries so
   a closing window takes effect within minutes, as takedowns already do. Packaging must not double
   storage: encrypt once in CMAF with the `cbcs` scheme, which FairPlay, Widevine and recent
   PlayReady versions all accept, instead of storing a `cenc` and a `cbcs` copy of every rendition.
   The cache key still excludes the per-session token (section 3), because encrypted segments are
   identical for every viewer and only the license is personal. The license server joins the 2 s
   start budget, so it gets the playback API's availability target and its request is issued
   alongside the manifest fetch ([`security`](../security/) section 11).

   </details>

4. **The service has no ISP-embedded caches and pays a commercial CDN per GB, so delivery cost must
   fall 3x.**

   <details><summary>What changes</summary>

   The 900 PB/day of section 2 is ~27 EB a month, so bits per view dominate the bill and compute
   becomes the cheap side of every trade ([`networking`](../networking/) section 12). Re-encode the
   popular head in AV1 (~30% fewer bits, the conservative figure of section 11): at an assumed
   \$0.005/GB, 30% of a 10-minute view at 2 Mbit/s (150 MB) saves ~\$0.0002, while an AV1 encode at
   an assumed 5x H.264's 10 core-s per second of source costs 30,000 core-s (8.3 core-hours),
   ~\$0.17 at section 11's \$0.02 per core-hour, so it pays back after ~750 views. Per-title ladders and capping phones at the
   resolution their screens can show stack on top, and a second CDN steered by price as well as
   performance adds negotiating leverage. If all of that falls short of 3x, the remaining lever is
   the one this variant removed: own PoPs and ISP caches, a build-vs-buy decision made with the
   arithmetic above.

   </details>

---

## 15. Real-world references

- **YouTube scale**: "over a billion hours" watched per day (YouTube official blog, 2017); "500
  hours of video uploaded every minute" (YouTube, 2019). Used here for orders of magnitude only.
- **Vitess**: built at YouTube (from 2010) to shard MySQL metadata; open-sourced, now a CNCF
  project (Vitess documentation, "History").
- **Google VCU**: Ranganathan et al., *Warehouse-scale video acceleration: co-design and deployment
  in the wild*, ASPLOS 2021. A transcoding ASIC deployed in YouTube's fleet because multi-codec
  transcoding at upload scale was a major compute cost.
- **Facebook SVE**: Huang et al., *SVE: Distributed Video Processing at Facebook Scale*, SOSP 2017.
  Splits videos while they upload and processes segments in parallel to cut time to playable.
- **Netflix Open Connect**: Netflix's CDN of appliances inside ISPs and at IXPs, filled off-peak
  (*Open Connect Overview*, openconnect.netflix.com); case study in [`networking`](../networking/).
  Netflix Tech Blog, *Serving 100 Gbps from an Open Connect Appliance*, 2017.
- **Netflix encoding**: *Per-Title Encode Optimization* (2015), *Toward a Practical Perceptual Video
  Quality Metric* (VMAF, 2016), *Dynamic optimizer: a perceptual video encoding optimization
  framework* (2018), *The Netflix Cosmos Platform* (2021), all Netflix Tech Blog.
- **ABR research**: Huang et al., *A Buffer-Based Approach to Rate Adaptation: Evidence from a Large
  Video Streaming Service*, SIGCOMM 2014 (Netflix); Yin et al., *A Control-Theoretic Approach for
  Dynamic Adaptive Video Streaming over HTTP*, SIGCOMM 2015; Mao et al., *Neural Adaptive Video
  Streaming with Pensieve*, SIGCOMM 2017.
- **Standards**: HTTP Live Streaming, RFC 8216 (2017); MPEG-DASH, ISO/IEC 23009-1; CMAF, ISO/IEC
  23000-19.

Related designs: [`27-instagram.md`](27-instagram.md), [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md)
(the same exactly-once counting).
