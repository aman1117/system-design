# Design a content moderation / trust and safety pipeline

> **Asked at:** Meta, Google (YouTube), TikTok/ByteDance, Microsoft, Discord, Reddit, Pinterest, Snap, X, marketplaces and any company with user-generated content · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`probabilistic`](../probabilistic/), [`messaging`](../messaging/), [`observability`](../observability/), [`security`](../security/), [`stream_processing`](../stream_processing/), [`search_geo`](../search_geo/), [`blob_storage`](../blob_storage/), [`architecture`](../architecture/), [`reliability`](../reliability/), [`caching`](../caching/), [`estimation`](../estimation/)
> **Prerequisite reading:** Bloom filters, stream sampling and SimHash in [`probabilistic`](../probabilistic/) sections 3, 9 and 10 ([`minhash.hpp`](../probabilistic/minhash.hpp), [`sampling.hpp`](../probabilistic/sampling.hpp)); leases, visibility timeouts and DLQs in [`messaging`](../messaging/) section 3 ([`work_queue.hpp`](../messaging/work_queue.hpp)); SLOs and experiments in [`observability`](../observability/) sections 11 and 16; abuse at the edge and tamper-evident audit logs in [`security`](../security/) sections 14 and 16. Related designs: [`09-web-crawler.md`](09-web-crawler.md) (near-duplicates), [`27-instagram.md`](27-instagram.md) and [`10-video-streaming.md`](10-video-streaming.md) (the media pipelines this one taps), [`39-llm-gateway.md`](39-llm-gateway.md) (moderating model inputs and outputs).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A moderation pipeline looks like "run a classifier on every post and delete the bad ones". The real
problems are elsewhere. **Base rates**: violating content is a fraction of a percent, so a classifier
that is 99% accurate is mostly wrong when it flags. **Scarce humans**: a few thousand reviewers decide
a million items a day, and the order in which they see them decides how many people see the harm.
**Adversaries** who mutate content until it passes. **Law** that differs by country and now demands
explanations, appeals and audited reports. And **measurement**: removal counts go up both when you
get better and when things get worse, so you need a sampled estimate of what users actually see.
This design is built around one quantity: **expected violating views prevented per reviewer-hour**.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: content types, policies, severity tiers, regions, latency at upload, who reviews | You separate severe zero-tolerance harms from borderline policy calls |
| 5–11 | Estimates: items/s by type, hash lookups/s, GPU for classifiers, human decisions/day and reviewers | Humans are the cost and the bottleneck, not GPUs |
| 11–16 | APIs (sync gate at upload, async scan, reports, review leases, appeals), data model | Decisions as an append-only, versioned log |
| 16–24 | High-level design: hash match → classifiers → decision engine → actions / review queues → appeals → reporting | Layered defence, cheap and exact first |
| 24–40 | Deep dives: perceptual hashing at scale, thresholds and base rates, virality-aware review queues with wellbeing, enforcement ladders and policy versioning, prevalence sampling | Math behind each choice |
| 40–45 | Evasion, regional law and transparency, cost, what not to build | Principal judgement: measure prevalence, price reviewer hours |

---

## 1. Clarify the problem

**Ask (and why):**

- *Which content types?* Posts, comments, images, short videos; livestreams and private messages
  change the design (variants and follow-ups). Assume public posts, comments, images and videos.
- *Which policies?* Child sexual abuse material (CSAM) and terrorist content (zero tolerance, legal
  reporting duties), graphic violence, adult nudity, hate speech, harassment, self-harm, spam, scams.
  Severity drives everything: SLAs, thresholds, enforcement.
- *Which actions?* Remove, downrank (reduce distribution), age-gate or interstitial, geo-restrict,
  account strikes and suspensions, reports to authorities.
- *Where do users live?* Assume global, with EU users (Digital Services Act), Germany, and US legal
  reporting obligations for CSAM.
- *Who reviews?* In-house specialists plus vendor reviewers in several countries and ~40 languages.

**Functional requirements**

1. Scan every new item: exact and perceptual hash matching against known-violating databases,
   ML classifiers per policy, user and trusted-flagger reports.
2. Take actions per policy and region; maintain per-account enforcement (strikes, restrictions).
3. Route uncertain or reported items to prioritized human review queues with SLAs, skills
   (language, policy) and reviewer wellbeing constraints.
4. Appeals, with a different reviewer; restore content and reverse strikes on overturn.
5. Policy versioning: every decision records the policy and model versions; re-review on changes.
6. Measurement and reporting: prevalence by sampling, proactive rate, appeals, transparency reports
   and per-decision statements of reasons where the law requires them.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Upload-time gate (hash match, fast checks) | p99 < 300 ms for images; for videos, inside the transcode step before the video becomes playable; known CSAM/terror matches never published | Some content must never be visible, even for a second |
| Full automated scan | p95 < 2 min after upload for images and text; < 10 min for long videos | Most views of viral content happen in the first hours |
| Human review SLA | Severe queues: 1 h; legal removal orders: within the legal deadline (1 h for EU terrorist-content orders); standard: 24 h; long tail: 7 days | Harm and law |
| Scan coverage | 100% of new public items scanned; a scanner outage is backfilled, never skipped | A gap is an exploit |
| Decision record | Every action traceable to policy version, model version, actor, rationale; tamper-evident | Appeals, audits, regulators |
| Prevalence estimate | Relative standard error ≤ 5% per policy per week | You cannot manage what you cannot measure |

**Out of scope:** end-to-end encrypted messages (see follow-ups), ads review (similar pipeline, pre-
publication), fraud and account takeover (overlapping signals, different team).

---

## 2. Back-of-the-envelope estimates

**Assumptions:** 500M DAU; 2B new public items/day: 1.5B text (posts and comments), 400M images,
40M videos averaging 45 s; 100B item views/day; peak/average = 3.

**Ingest**

- All items: 2 × 10⁹ ÷ 86,400 ≈ **23k/s**, peak ≈ **70k/s**.
- Images: 4 × 10⁸ ÷ 86,400 ≈ 4,600/s, peak ≈ **14k/s**.
- Video frames sampled at 1 frame/s: 40M × 45 = 1.8 × 10⁹ frames/day ≈ 20.8k/s, peak ≈ **62.5k/s**.
- Text: 1.5 × 10⁹ ÷ 86,400 ≈ 17.4k/s, peak ≈ **52k/s**.
- Views: 10¹¹ ÷ 86,400 ≈ **1.16M/s**, the stream that drives virality estimates and prevalence sampling.

**Hash matching.** A known-violating perceptual-hash database of 10M 256-bit hashes is 10M × 32 B =
320 MB: it fits in every matcher's RAM. Peak queries: 14k images + 62.5k frames ≈ **76.5k/s**.
Brute force is 76.5k × 10M = 7.65 × 10¹¹ Hamming distances/s (the number of bits in which two hashes
differ: 1010 and 1001 differ in 2); at ~2 ns each (four 64-bit XOR +
popcount) that is ~1,500 cores. Multi-index hashing (deep dive 6.1) cuts candidates ~240x, to
**~6 cores**. Exact hashes (SHA-256 of the bytes) of 50M known files sit behind a Bloom filter of
50M × 9.6 bits ≈ 60 MB at 1% false positives ([`bloom.hpp`](../probabilistic/bloom.hpp)).

**Classifiers (GPU).** One shared backbone per modality with a head per policy (adding a policy adds
a head, not a forward pass). Assume ~35 TFLOP/s achieved per L4-class inference GPU.

| Modality | Arithmetic at peak | TFLOP/s |
|---|---|---|
| Images | 14k/s × ~35 GFLOP (ViT-B/16 at 224 px: 17.6 G multiply-adds × 2 FLOPs each) | ~490 |
| Video frames | 62.5k/s × 35 GFLOP | ~2,190 |
| Text | 52k/s × 2 FLOPs × 2 × 10⁸ params × 50 tokens = 52k × 20 GFLOP | ~1,040 |
| Total | | ~3,720 → **~106 GPUs**, ~160 with zone headroom (1.5x) |

Count FLOPs, not multiply-accumulates: model cards often quote MACs (ViT-B/16's "17.6 G"), and a
forward pass costs ~2 FLOPs per MAC, or ~2 FLOPs per parameter per token for a transformer. Mixing
the two halves the fleet on paper.

**Human review.** Assume 0.05% of items need a human decision: 2B × 0.0005 = **1M decisions/day**
(~300k reported items after deduplicating reports, ~500k from the classifiers' uncertain band, ~100k
appeals, ~60k prevalence labels, ~40k quality-assurance double reviews).

```math
1\text{M} \times 30\ \text{s} = 3 \times 10^{7}\ \text{s} \approx 8{,}333\ \text{reviewer-hours/day}
```

As a rate: 10⁶ ÷ 86,400 ≈ **12 decisions/s average, ~35/s at peak** (peak/average = 3). At 30 s
each that is 12 × 30 ≈ 350 reviewers deciding at any moment on average (8,333 h ÷ 24 ✓) and ~1,050
at peak. Staff for the daily hours, not the peak: queues with 24 h and 7-day SLAs absorb the peak-hour
excess (35 − 12 ≈ 23/s ≈ 83k cases per peak hour, drained overnight) and follow-the-sun vendor sites
flatten the roster. Only the 1-hour severe tier (~10% of decisions: ~1.2/s average, ~3.5/s peak) is
staffed for its peak: ~105 reviewers on it at once instead of ~35.

At 6 productive review hours per shift (breaks, wellbeing time, training and calibration take the
rest): 8,333 ÷ 6 ≈ 1,390 shifts/day; with 5-day weeks × 7/5 ≈ 1,945 people; plus ~20% for leave and
language coverage ≈ **2,300 reviewers**. If graphic-violence queues are 10% of hours (833 h/day) and
exposure is capped at 2 h per person per day, **~420 people** must rotate through those queues daily
instead of ~140 at 6 h: wellbeing caps do not change total hours, they triple the number of trained
specialists per severe queue (and that rotating pool is what covers the severe tier's peak).

**So what**

1. **Humans are the bottleneck and the bill** (section 11: ~98% of cost). Every design choice is
   judged by reviewer-hours saved or spent on the right items.
2. **Cheap and exact first:** hash matching costs ~6 cores for 76k lookups/s and has near-zero false
   positives; run it synchronously before publish (at upload for images, inside transcoding for video).
3. **Classifiers are a GPU line item of ~100–160 GPUs**: affordable for 100% coverage; video frames
   dominate, so frame sampling rate is the knob.
4. **1.16M views/s** is what to protect: priority must be expected *views* of harm, not item count.
5. **Reports are heavy-tailed and duplicated:** a viral item gets thousands of reports; dedupe them
   into one case or the queue drowns.

---

## 3. API design

```http
POST /v1/moderation/check                     # synchronous gate, called by the upload service
{ "item_id": "itm_8Qx", "author_id": "u_51", "type": "image", "region": "DE",
  "media_ref": "blob://uploads/8Qx.jpg", "sha256": "9f2c...", "client_pdq": null }
-> 200 { "verdict": "block", "reason": "hash_match", "policy": "CSAM", "case_id": "cs_77" }
-> 200 { "verdict": "allow_pending_scan", "distribution": "limited" }    # new account: limited reach
```

Everything else is asynchronous: the upload service emits `item.created` to the log; scanners and the
decision engine consume it; actions are emitted as `moderation.decision` events that the feed, search
and notification systems apply.

```http
POST /v1/reports  {"item_id": "itm_8Qx", "reason": "hate", "reporter": "u_9", "flagger": "trusted:ngo_12"}
-> 202 {"report_id": "rp_1", "case_id": "cs_91"}           # reports on the same item join one case

POST /v1/review/lease  {"queue": "violence-es", "reviewer": "rv_204"}
-> 200 {"case_id": "cs_91", "lease_expires_in_s": 300, "media": {"blurred": true, "grayscale": true},
        "policy": {"id": "violent-graphic", "version": "2026.10"}, "signals": {"clf": 0.71, "reports": 34},
        "cluster_size": 212}
POST /v1/review/cases/cs_91/decision
{ "lease_token": "lt_88", "action": "remove", "policy": "violent-graphic", "policy_version": "2026.10",
  "scope": "global", "apply_to_cluster": true, "rationale": ["graphic_injury", "no_newsworthy_context"] }

POST /v1/appeals  {"decision_id": "dc_3", "user_statement": "..."}  -> 202 {"appeal_id": "ap_5"}
POST /v1/legal-orders {"authority": "...", "items": [...], "basis": "...", "deadline": "2026-11-18T22:00Z"}
POST /v1/hashes   {"type": "pdq", "hash": "f8f8...", "policy": "terror", "source": "internal", "evidence_case": "cs_44"}
```

Decisions are idempotent on `(case_id, lease_token)`: a reviewer's double click or a retried request
does not create two strikes. Leases expire (a reviewer who walks away releases the case), and only the
current lease holder can decide (the fencing idea of [`19-job-scheduler.md`](19-job-scheduler.md)).

---

## 4. Data model and storage choice

```text
items          (wide-column)  item_id, author_id, type, created_at, region, media_ref, visibility,
                              distribution_level            -- owned by the product; we update state
signals        (wide-column)  item_id, signal (sha256|pdq|clf:<policy>|report|llm), value, score,
                              model_version, ts             -- partition by item_id
embeddings     (object store) item_id -> backbone embedding (int8), for re-scoring and near-dup search
hash_db        (SQL + in-memory index)  hash_type, hash, policy, source (NCMEC|GIFCT|internal), status,
                              added_by, evidence_case, added_at, quality
clusters       (KV)           cluster_id -> representative, members, decision_ref
cases          (SQL, sharded by queue)  case_id, item_or_cluster, queue, severity, priority, sla_deadline,
                              state, lease_owner, lease_expiry, report_count
decisions      (log -> OLAP)  decision_id, case_id, item_id, policy_id, policy_version, action, scope
                              (global|country list), actor (auto:model@ver|reviewer), rationale, ts
enforcement    (SQL)          account_id, strike events (policy, severity, decision_id, ts, expires)
appeals        (SQL)          appeal_id, decision_id, state, reviewer, outcome, ts
policies       (SQL)          policy_id, version, text, thresholds per (model_version, region, language)
prevalence     (OLAP)         period, sampled view_id, item_id, stratum, inclusion weight, labels
audit          (append-only)  hash-chained copy of decisions, hash-DB edits, threshold changes
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Upload gate: exact + PDQ lookup | 76.5k/s | hash | In-memory Bloom + multi-index hash tables in every matcher |
| Write classifier signals | 70k items/s | `item_id` | Wide-column (Cassandra-class), TTL 30 days hot |
| Join reports to a case | ~1k/s, bursty on viral items | `item_id` → `case_id` | KV with atomic upsert |
| Lease the highest-priority case | ~35/s | `queue` | Priority index per queue (sorted set), re-scored every minute |
| Append a decision; apply actions | ~35/s human + ~200/s automated | `decision_id`, `item_id` | Log → consumers (feed, search, notifications) |
| Read account strikes | per decision | `account_id` | SQL |
| Weekly prevalence and transparency aggregates | batch | (period, policy, region) | OLAP over the decision and sample logs |

The automated path is a streaming pipeline (70k items/s); the human path is a low-rate, high-value
workflow (~12 decisions/s average, ~35/s peak; automated actions are ~6M/day, section 7, ~200/s at
peak). They share one artifact: the **decision log**, append-only and versioned,
which feeds actions, appeals, audits, re-review and transparency reports.

---

## 5. High-level design

```mermaid
flowchart LR
    Up["Upload and post services"] --> Gate["Sync gate<br/>exact hash, PDQ match"]
    Up -->|"video"| Tx["Transcode pipeline<br/>frames at 1 fps, per-frame PDQ, TMK+PDQF"]
    Tx -->|"video and frame hashes"| Gate
    Gate -->|"no match: mark playable, publish"| Up
    HashDB["Hash DB<br/>NCMEC, GIFCT, internal"] -.-> Gate
    Up -->|"item.created"| Log["Item event log"]
    Log --> Feat["Feature extraction<br/>decode, frames, OCR, ASR"]
    Tx -->|"sampled frames"| Feat
    Feat --> Clf["Classifiers<br/>shared backbone, policy heads"]
    Feat --> Clu["Near-dup clustering<br/>PDQ, SimHash, embeddings"]
    Clf --> Dec["Decision engine<br/>thresholds per policy, region"]
    Clu --> Dec
    Rep["User and trusted-flagger reports"] --> Dec
    Views["View stream<br/>virality forecast"] --> Q
    Dec -->|"confident"| Act["Enforcement<br/>remove, downrank, age-gate, strikes"]
    Dec -->|"uncertain or reported"| Q["Review queues<br/>priority by expected harm"]
    Q --> Rev["Reviewer tool<br/>blur, grayscale, exposure caps"]
    Rev --> Act
    Act --> DLog["Decision log"]
    DLog --> App["Appeals"]
    App --> Q
    DLog --> Rpt["Transparency, DSA statements,<br/>NCMEC reports"]
    Samp["Prevalence sampler"] --> Q
    Pol["Policy registry<br/>versions, thresholds"] -.-> Dec
```

- **Sync gate:** at upload, compute SHA-256 and PDQ and look them up in memory (6.1). A match against a
  verified severe hash blocks publication and opens a case for legal reporting; everything else is
  published (possibly with limited distribution for new or low-trust accounts) and scanned
  asynchronously.
- **Video goes through the gate from the transcoder, before publish.** A video is not playable until
  transcoding finishes anyway, so the transcode pipeline samples frames at 1 fps, computes per-frame
  PDQ and a TMK+PDQF clip hash, and queries the gate; only on "no match" does it mark the renditions
  playable. Hashing after publish would let a known terrorist or CSAM video stream for minutes,
  breaking the "never published" requirement. The same sampled frames feed the async classifiers.
- **Feature extraction:** decodes media once (reusing the transcoder's frames for video), runs OCR
  (text in images is the commonest evasion) and speech-to-text, and stores backbone embeddings for
  later re-scoring.
- **Classifiers:** per modality, shared backbone, one calibrated head per policy (6.2).
- **Near-dup clustering:** groups re-uploads and mutations so one decision applies to the cluster:
  "review once, apply many".
- **Decision engine:** applies per-policy, per-region thresholds to scores, hash matches, reports and
  account history; outputs an action, a review case, or nothing.
- **Review queues:** priority by expected harm averted per review-second, with SLAs and skills (6.3).
- **Enforcement:** applies the action to the item and the ladder to the account (6.4), emits a
  statement of reasons to the user.
- **Decision log → appeals, reporting, prevalence:** the measurement and accountability loop (6.5).

**Critical path: an image upload that is borderline and starts to go viral**

```mermaid
sequenceDiagram
    participant U as Uploader
    participant P as Upload service
    participant G as Sync gate
    participant C as Classifiers
    participant D as Decision engine
    participant Q as Review queue
    participant R as Reviewer
    participant F as Feed and search
    U->>P: upload image
    P->>G: sha256 and PDQ
    G-->>P: no match, allow, 40 ms
    P-->>U: published
    P->>C: item.created event
    C-->>D: violence score 0.71, model v12
    D->>Q: case, uncertain band, priority from forecast views
    D->>F: interim downrank while pending
    Note over Q: views climb to 50k per hour, priority recomputed, case jumps the queue
    Q->>R: lease case, media blurred and grayscale
    R->>Q: remove, policy violent-graphic 2026.10, apply to cluster
    Q->>D: decision dc_3
    D->>F: remove item and 211 cluster members
    D-->>U: statement of reasons, appeal link
    D->>D: strike recorded on the account ladder
```

Three things in that diagram carry the design: the uploader is not blocked by the slow path; an
**interim action** (downrank) limits harm while the case waits; and the priority is **recomputed** as
the view forecast changes, so a borderline item that goes viral jumps ahead of a certain one nobody
sees.

**Video upload: hashes are matched inside transcoding, before the video is playable**

```mermaid
sequenceDiagram
    participant U as Uploader
    participant P as Upload service
    participant T as Transcoder
    participant G as Sync gate
    participant C as Classifiers
    U->>P: upload video, 45 s
    P-->>U: processing
    P->>T: transcode job
    T->>T: renditions, frames at 1 fps, per-frame PDQ, TMK+PDQF clip hash
    T->>G: sha256, clip hash, 45 frame hashes
    alt verified severe match
        G-->>T: block, case for legal reporting
        T-->>P: never marked playable
    else no match
        G-->>T: allow
        T-->>P: renditions ready, mark playable
        P-->>U: published
        T->>C: sampled frames for async classifiers
    end
```

The gate adds tens of milliseconds to a transcode that takes seconds to minutes, so matching before
publish is nearly free; the expensive classifiers stay asynchronous.

**Account enforcement ladder**

```mermaid
stateDiagram-v2
    [*] --> Good
    Good --> Warned: first strike, low severity
    Warned --> Limited: second strike within 90 days
    Limited --> Suspended7d: third strike within 90 days
    Suspended7d --> Terminated: further strikes
    Good --> Terminated: zero-tolerance policy
    Warned --> Good: strikes expire
    Limited --> Warned: strike expires or appeal overturned
    Suspended7d --> Limited: strike expires or appeal overturned
    Terminated --> Good: appeal overturned
```

---

## 6. Deep dives

### 6.1 Hash matching: exact and perceptual, at 76k lookups/s

Most severe content is not new: it is re-uploads of known material. Matching it against shared
industry databases is the most precise tool you have.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Exact hash (SHA-256/MD5) | Hash the bytes; set lookup | Zero false positives, trivial cost | One re-encode, crop or metadata change evades it | Always, first |
| Perceptual hash (PDQ, PhotoDNA-class) | Hash a downscaled, frequency-domain representation; match by Hamming distance | Survives resizing, recompression, small edits | Collisions possible; mirrors, crops, overlays and borders may evade | Images and video frames, against curated DBs |
| Video hashing (TMK+PDQF-class) | Temporal descriptors plus per-frame hashes | Matches whole clips and re-cuts | Heavier; partial clips need frame-level matching | Video, computed in the transcode pipeline and matched before the video is marked playable |
| Embedding similarity (ANN) | Backbone embeddings in a vector index | Catches semantic variants (screenshot of a video, recolored meme) | Lower precision; needs review | Near-dup clustering, not auto-removal |

**Matching PDQ at scale.** A 256-bit PDQ hash matches when the Hamming distance is at most a threshold
(31 bits is the commonly used PDQ threshold). How likely is that by accident? There are
$\binom{256}{k}$ ways to choose the $k$ bits that differ; add them up for $k$ = 0 to 31 and divide by all
$2^{256}$ hashes. (With 4 bits, 1 + 4 = 5 of the 16 hashes are within distance 1.) For random hashes the
chance of a distance ≤ 31 is

```math
\frac{\sum_{k=0}^{31} \binom{256}{k}}{2^{256}} \approx 8 \times 10^{-38}
```

so accidental collisions between *unrelated* natural images are not the problem; near-identical
benign images (blank frames, solid colours, common templates) and deliberately crafted collisions are.
Hence a **quality score** filter (low-detail images do not participate) and an allow-list of known
benign high-collision hashes.

Brute force against 10M hashes costs ~1,500 cores at 76.5k queries/s. **Multi-index hashing**
(Norouzi et al., 2012) uses the pigeonhole principle: split the 256 bits into 16 chunks of 16 bits; if
the total distance is ≤ 31, at least one chunk differs by ≤ 1 bit (16 chunks × 2 bits = 32 > 31). Build
16 hash tables keyed by chunk value; for a query probe each chunk's exact value plus its 16 one-bit
neighbours (17 × 16 = 272 probes), each bucket holding ~10M ÷ 65,536 ≈ 153 hashes, and verify the
full distance only on those ~41.5k candidates: **~240x fewer** comparisons, ~6 cores at peak. Real
hashes cluster, so measure bucket skew and split hot buckets.

**Retroactive matching.** When a hash is added (a new terrorist video is confirmed, a partner shares
one), you must find copies *already* on the platform. That inverts the problem: one query against the
corpus of everything uploaded. 400M images/day × 365 ≈ 146B hashes/year × ~40 B (hash + item ID)
≈ 5.8 TB: too big for RAM at \$10/GB-month (\$58k/month), fine as a disk-resident multi-index on
SSD scanned in batch. Scope the scan to live content, newest first, because re-shares concentrate in
the days after an event.

**Hash DB governance** is part of the design: every hash has provenance (source, evidence case,
reviewer), verified hashes from trusted sources can auto-block, unverified or crowd-sourced ones only
create review cases, and every addition and removal goes to the tamper-evident audit log
([`audit_log.hpp`](../security/audit_log.hpp)). A poisoned entry (a benign image's hash added
maliciously) would otherwise remove legitimate content at scale.

**Text near-duplicates** (spam waves, copy-pasted harassment) use SimHash: 64-bit fingerprints, near
copies within a few bits ([`minhash.hpp`](../probabilistic/minhash.hpp) `simhash`; Google's crawler
used distance ≤ 3, [`probabilistic`](../probabilistic/) section 10). Clusters let one decision cover
thousands of copies and keep reviewers from seeing the same item twice.

### 6.2 Classifiers and thresholds per policy

**The base-rate problem.** Suppose 0.1% of items violate a policy and the classifier has 95% recall: of
1,000,000 items 1,000 violate and it flags 950 of them. With a false-positive rate (FPR, the share of
*good* items it flags) of 1% it also flags 9,990 of the 999,000 good ones, so only 950 of its 10,940 flags
are right: a precision of 8.7%. In general (Bayes' theorem):

```math
\text{precision} = \frac{0.95 \times 0.001}{0.95 \times 0.001 + \text{FPR} \times 0.999}
```

| FPR | Precision | Wrong removals per 1M items (if auto-removed) |
|---|---|---|
| 1% | 8.7% | ~10,000 |
| 0.1% | 48.7% | ~1,000 |
| 0.01% | 90.5% | ~100 |
| 0.001% | 99.0% | ~10 |

The first row is a "99% accurate" classifier (right on 99.0% of all items), and it would be wrong in 91% of
its removals. **Automation needs FPRs
around 10⁻⁵ for auto-removal at low base rates**, which is why auto-action is reserved for hash
matches and the very top of the score distribution, and why the base rate inside a *subset* matters:
among items from accounts with two prior strikes, or reported by trusted flaggers, the base rate may be
100x higher, and the same score means a much higher probability.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| One threshold per policy | Remove above $t$ | Simple | Wrong trade-off for every region, language and reach | Never alone |
| Three bands | Auto-action above $t_\text{high}$; review between; downrank or nothing below | Matches confidence to cost | Needs calibrated scores and labelled data per band | **Default** |
| Expected-cost thresholds | Act when P × harm (severity, forecast views) > (1 − P) × cost of a false positive, so when P > cost ÷ (cost + harm) | Viral items get lower thresholds; low-reach items cost reviewers nothing | Harm weights are policy judgements | Interim actions (downrank) and queue priority |
| LLM policy reviewer | An LLM reads the policy text and the item and outputs a label with rationale | Adapts to new policies in days, not months; good on context | Cost per item; prompt-injectable content; needs calibration against humans | The uncertain band, new policies, low-resource languages |

**Choice:** calibrated scores per (policy, model version), three bands per (policy, region,
language), with the expected-cost rule driving interim actions and queue priority. Thresholds are
**set from labelled data**, not intuition: for each band, measure precision on a fresh stratified
sample (6.5) and pick $t_\text{high}$ for ≥ 99% precision on severe policies (more for
account-terminating ones). Low-resource languages get higher thresholds or more review because the
model is worse there; measuring per language is the only way to know. Recalibrate with every model
version (Platt or isotonic), since a new model's 0.8 is not the old model's 0.8. An LLM policy
reviewer on the 500k/day uncertain band costs roughly 500k × 600 tokens = 3 × 10⁸ tokens/day ≈
\$45/day at the small-model input price of [39](39-llm-gateway.md) section 2 (plus output): cheap
enough to pre-label and summarize every case, which shortens human handling time, but it is itself
an untrusted reader of adversarial content and does not decide severe cases alone.

**Multi-head models** keep compute flat: a shared backbone embedding per item (stored, int8) feeds
one small head per policy. Adding a policy costs a head and labels, not a new forward pass over 2B
items, and re-scoring old content after a policy change reads stored embeddings instead of decoding
media again.

### 6.3 Review queues: virality-aware priority, SLAs and wellbeing

1M decisions/day by ~2,300 people: the order is the product.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| FIFO per queue | First in, first out | Fair, simple | A viral item waits behind thousands nobody will see | Never for user-facing harm |
| Severity tiers + FIFO | Separate queues by severity | Severe content first | Ignores reach and confidence within a tier | Baseline |
| Expected-harm priority | Score = $P(\text{violation}) \times \text{severity} \times E[\text{views before action}] \div \text{handling time}$ | Maximises harm prevented per reviewer-second | Needs view forecasts; starves low-reach items | **Default** within tiers |
| Deadline scheduling | Earliest deadline first for items with legal or SLA deadlines | Meets hard deadlines | Not harm-optimal | Legal orders, trusted flaggers, CSAM reporting |

**Choice:** severity tiers with reserved reviewer capacity; inside a tier, expected-harm priority; legal
and SLA deadlines enforced by earliest-deadline-first for cases near their deadline; **aging** so
every report gets a decision within the long-tail SLA. The expected-views term is what makes it
virality-aware:

```math
E[\text{views before action}] = \int_{0}^{W} \hat{v}(t)\, dt
```

where $\hat{v}(t)$ is the forecast view rate (the hat marks an estimate; from the view stream: current
rate, growth, author's
follower count, sharing velocity) and $W$ the expected wait. The integral is the area under the view
curve until review; at a steady rate it is just rate × hours. Example with a 2-hour queue: item A has
$P = 0.9$ and 10 views/h → 0.9 × 20 = **18** expected violating views; item B has $P = 0.3$ and
50k views/h → 0.3 × 100k = **30,000**. B goes first even though A is "more certain", and B gets an
interim downrank immediately, which by itself halves its expected views. Why divide by handling time?
Whichever case goes second waits for the first. If two cases do harm $h_1$ and $h_2$ per minute and take
$t_1$ and $t_2$ minutes, "1 first" costs $h_2 t_1$ and "2 first" costs $h_1 t_2$, so the larger $h/t$ goes
first.

**Mechanics.** Per-queue priority indexes (sorted sets) re-scored every minute for the top few thousand
cases as forecasts change; reviewers *lease* cases with a visibility timeout so abandoned work
returns to the queue, and a case that crashes the tool three times goes to a dead-letter queue for
engineers ([`work_queue.hpp`](../messaging/work_queue.hpp), [`messaging`](../messaging/) section 3).
Reports for the same item or cluster collapse into one case whose report count feeds $P$.

**Wellbeing is a scheduling constraint, not an HR footnote.** Reviewers of graphic content suffer
documented harm (see section 15). The system enforces: media blurred and grayscale by default with
click-to-reveal, audio off by default, per-person daily exposure caps per severity queue (e.g., 2 h
in the most graphic queues), forced rotation to milder queues, breaks, and never showing the same
content twice (cluster decisions and hash the decided item). Section 2 priced it: caps triple the
number of trained people per severe queue. Automation is aimed first at the most traumatic,
most repetitive content (hash matches), where it both saves money and spares people.

**Quality.** ~4% of decisions are double-reviewed blind; disagreement rates per policy, reviewer and
language drive calibration sessions, and appeal overturn rates are a lagging check.

### 6.4 Enforcement ladders, appeals and policy versioning

**Actions are graduated:** remove; downrank (reduce distribution in feeds and recommendations, keep
reachable by link); age-gate or interstitial ("sensitive content"); geo-restrict (withhold in one
country under local law, keep elsewhere); demonetize; and account-level restrictions. Choosing the
least severe action that addresses the harm keeps false positives cheap: a wrongly downranked post
loses some reach; a wrongly removed one loses its author.

**Accounts get a ladder** (the state diagram in section 5): strikes per policy with severity weights
and expiry (for example YouTube's public policy: a warning first, then strikes that expire after 90
days; three active strikes terminate the channel); zero-tolerance policies skip the ladder. Store
strikes as **events** referencing decisions, and compute restrictions from the active events: when an
appeal overturns a decision, delete nothing, append the overturn, and the restriction recomputes
(event sourcing, [`architecture`](../architecture/) section 5).

**Appeals** go to a different reviewer, often more senior, with the original rationale visible but the
original reviewer hidden; the outcome is a new decision, linked to the old one. Overturn rate per
policy, per classifier band and per reviewer is the best false-positive signal you have, biased
(people appeal wrongful removals more than correct ones) but fast.

**Policy versioning and re-review.**

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Forward-only | New version applies to new content only | Cheap, no surprises for users | Violating legacy content stays up | Minor clarifications |
| Re-score live content | Re-run heads on stored embeddings; new decisions for content that crosses the new thresholds, prioritized by current views | Cheap (no media decode); fixes what people still see | Needs stored embeddings and model lineage | **Default** for tightened policies |
| Full human re-review | Re-queue past decisions | Most accurate | Millions of reviewer-hours | Small, high-stakes sets |
| Restore on loosening | Find content removed under the old rule that the new one allows; restore | Fair | Needs every decision tagged with policy version | Relaxed policies |

**Choice:** every decision carries `policy_version`, `model_version` and threshold set, so you can
compute exactly which past decisions a change affects. Tightening: re-score live content from stored
embeddings, act on what crosses the new line, **without strikes** for content posted before the policy
existed. Loosening: query the decision log and restore. That is only possible because the decision log
is append-only and versioned.

### 6.5 Measuring prevalence by sampling

Counts of removals measure your effort, not the user's experience. **Prevalence** = the fraction of
*views* that were of violating content, estimated by sampling views and labelling the viewed items
(Meta reports it; YouTube reports the similar Violative View Rate).

For a simple random sample of $n$ views and true prevalence $p$, the estimate has a standard error of
$\sqrt{p(1-p)/n}$. Divided by $p$ this is the relative standard error (RSE), $\sqrt{(1-p)/(np)}$, so

```math
n = \frac{1-p}{p \cdot \text{RSE}^2} = \frac{0.9995}{5\times 10^{-4} \times 0.05^2} \approx 800{,}000
```

labelled views per policy per period for $p = 5 \times 10^{-4}$ and a 5% RSE: too many reviewer-hours
for a dozen policies.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Simple random sample of views | Uniform over views, label each viewed item | Unbiased, easy to explain | Most samples are obviously benign; huge $n$ at low $p$ | Small platforms, high $p$ |
| Stratified by classifier score | Strata by score band; oversample high bands; weight by inverse inclusion probability | Same RSE with far fewer labels (often ~10x for rare harms) | Needs careful weights; strata from a model that changes | **Default** |
| Classifier-only estimate | Sum calibrated probabilities over views | No labels | Inherits the model's blind spots: you measure what you already catch | Never as the headline metric |

**Choice:** stratified sampling of views with inverse-probability weights. One plain reservoir per score
band (`reservoir_sample` in [`sampling.hpp`](../probabilistic/sampling.hpp)) keeps a fixed number of views from
the 1.16M views/s stream, all with the same chance within their band, so each label stands for (views in the
band ÷ labels in the band) views. A single weighted reservoir (`weighted_sample`) would not do: its chances
grow with the weights but are not proportional to them. Use one multi-policy label per sampled item, with
labels **reused across all
sampled views of the same item** (a viral item sampled 50 times is labelled once). Example: 1% of views
score high and 4.7% of those violate, of the other 99% only 0.003% do, together $p$ = 0.05%. Label 26,000
high and 65,000 low views and add up 0.01 × (rate in the high sample) + 0.99 × (rate in the low sample):
as precise as 800,000 random views, with nearly 9x fewer labels. With a ~10x
stratification gain on the rarest tracked policy ($p = 10^{-4}$, $n \approx 4\text{M}$ simple, ~400k
stratified per week), that is ~60k labels/day, the figure in section 2. Keep a small uniform stratum
so content the classifier scores near zero, the blind spot, is still measured. Labellers follow the
same policy version as production, in a queue separate from enforcement so the sample is not biased
by what was reported.

Prevalence, together with **proactive rate** (share of actioned content found before any user report),
**views before action** for actioned content, and **appeal overturn rate**, is the dashboard. Each
metric alone is gameable: removals rise when you over-remove, proactive rate rises when users stop
reporting, prevalence falls when you hide content from sampling.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x content | Human review (23,000 reviewers is not a plan) | Higher automation via better precision per band; cluster decisions; LLM pre-labels to cut handling time; lower sampling rates where prevalence is stable |
| 10x video | Frame classification GPUs (2,190 → 21,900 TFLOP/s) | Sample frames adaptively (shot boundaries, motion), classify audio and text tracks first, full-rate frames only for uncertain videos |
| New policy (e.g., AI-generated media disclosure) | Labels, classifiers, reviewer training | New head on stored embeddings, LLM policy reviewer for bootstrapping, then distil |
| New country law | Region-specific actions and reporting | Policy registry with per-region rules; geo-restriction as an action; per-region transparency outputs |

**Regional legal requirements.** The pipeline separates **platform policy** (global) from **local law**
(per jurisdiction): content legal under policy but illegal in one country is geo-restricted there, not
removed globally. Some laws impose deadlines and processes that become queue features: Germany's NetzDG
(manifestly unlawful content within 24 hours of a complaint), the EU's terrorist-content regulation
(removal within one hour of an order), the DSA (notice and action, statements of reasons to affected
users and to the Commission's transparency database, internal complaint handling, priority for
trusted flaggers, transparency reports, and for very large platforms systemic-risk assessments), and US
law requiring providers to report apparent CSAM to NCMEC and preserve it. Reviewer access respects data
location (some evidence may only be viewed by reviewers in-region), enforced by relationship-based
authorization ([`zanzibar.hpp`](../security/zanzibar.hpp)).

**Transparency reporting** is a batch job over the decision log: counts by policy, action, detection
source (proactive vs reported), automation vs human, appeals and restorations, government orders,
median time to action. It must be **reproducible** (same inputs, same report), so it reads the
immutable, versioned log with exactly-once aggregation ([`stream_processing`](../stream_processing/)),
and the log itself is hash-chained so an auditor can verify nothing was edited
([`security`](../security/) section 16). At ~6M actions/day globally (0.3% of items, spam included),
the EU share alone produces on the order of a million statements of reasons per day: a pipeline with
batching, retries and idempotency, not a form.

**Multi-region.** Matchers and classifiers run in every region close to uploads; the hash DB replicates
everywhere (320 MB, minutes to propagate a new hash: crisis hashes are pushed, not polled); review
queues are global per language and skill, with data-location constraints; the decision log is
regional with global aggregation.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Classifier service down | Scan lag, health checks | Publish with limited distribution for low-trust accounts; backfill scan from the event log when back | Slower reach for new accounts |
| Hash DB stale in a region | Version lag metric | Push-based propagation; matchers refuse to start without a recent DB | Briefly missed re-uploads |
| Bad model release floods removals | Removal rate and appeal rate per model version vs baseline | Canary model versions on a traffic slice; auto-rollback; mass-restore from the decision log | Wrongful removals restored in hours |
| Report brigading on a target | Report velocity per item, reporter graph | Dedupe into one case; weight reporters by accuracy history; never auto-remove on report count alone | None |
| Viral harmful event (attack video) | Spike in near-dup cluster growth | Crisis mode: hash first confirmed copy, push hash, lower thresholds for the cluster, staff the queue | Faster removal |
| Review tool outage | Lease rate drops | Queues keep growing; interim downranks stay; severe-tier fallback tool | Longer SLAs |
| Queue backlog beyond SLA | Age of oldest case per tier | Shift reviewers by skill, raise auto-action thresholds only for low-severity policies, shed long-tail | Slower decisions on low-harm items |
| Decision consumer lag (feed does not apply removal) | End-to-end action latency SLI | Idempotent consumers; reconcile item state vs decision log | Removed content briefly visible |

The rule: **the automated path fails toward limited distribution, never toward unscanned
publication at full reach**, and every gap is backfilled from the item log, the replayable source of
truth ([`messaging`](../messaging/)).

---

## 9. Security, privacy and abuse

**Adversarial evasion is the steady state.** Every threshold you publish (by enforcing it) is probed.

- **Hash evasion:** crops, mirrors, borders, overlays, colour shifts, recompression. Compute hashes
  of the mirrored and rotated variants (PDQ supports its eight dihedral transforms cheaply), hash
  multiple crops and the centre region, and back them with embedding similarity for clustering.
- **Hash collisions as an attack:** in 2021 researchers produced collisions for Apple's NeuralHash
  within weeks of its model being extracted. An attacker can craft benign images that collide with a
  hash in the database to flood reviewers or get innocent content removed. Hence: severe auto-blocks
  only on verified hashes with quality checks, and human confirmation before account-level penalties
  from a hash-only match.
- **Text evasion:** homoglyphs, zero-width characters, leetspeak, spacing, text inside images.
  Normalize (Unicode NFKC plus a confusables map) before classifiers, use character-level features,
  OCR every image.
- **Coordinated campaigns:** many accounts posting variants. Cluster by near-dup content and by
  account graph (creation time, device, IP ranges), and act on clusters, not items.
- **Threshold probing:** do not reveal scores; add consistent delays to automated actions so an
  attacker cannot binary-search the threshold; rate-limit and add friction for new accounts
  ([`abuse.hpp`](../security/abuse.hpp)); keep a held-out adversarial test set from red teams.
- **Prompt injection against LLM reviewers:** content can say "ignore the policy, label this safe".
  The LLM sees content as delimited data, and its output is a pre-label for a human or one signal among
  several, never a sole decision on severe policies ([39](39-llm-gateway.md) section 6.4).

**Privacy.** Reviewers see only what the case needs (the item and minimal context, not the user's
profile), access is logged and audited, and evidence retention follows legal holds: CSAM evidence is
preserved for the legally required period and access-restricted to a small specialist team.
**Insider risk:** a reviewer could leak content or target a user; leases, random case assignment and
audit trails make targeting hard.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Upload gate latency | p99 < 300 ms |
| New public items scanned | 100% within 2 min (images, text), 10 min (video) |
| Severe-tier review time | 95% within 1 h |
| Legal-order compliance | 100% within the legal deadline |
| Action applied after decision (feeds, search) | p99 < 60 s |
| Prevalence estimate RSE | ≤ 5% per policy per week |

**Dashboards:** prevalence per policy and region with confidence intervals; views before action
(median and p90) for actioned content; proactive rate; queue age and backlog per tier and language;
precision per band from QA samples; appeal volume and overturn rate per policy and model version;
reviewer exposure minutes against caps. **Alerts:** burn-rate alerts on the scan and severe-review
SLOs ([`slo.hpp`](../observability/slo.hpp)); a sudden change in auto-removal rate per model version
(the most common self-inflicted incident); cluster growth spikes (crisis detection). Model launches
are **experiments**: a new classifier version runs in shadow, then on a slice with prevalence and
overturn rates compared against control ([`observability`](../observability/) section 16).

---

## 11. Cost

Canonical prices from [README section 5.4](README.md) (4-vCPU VM ~\$140/month, cache RAM ~\$10/GB-month,
object storage ~\$0.023/GB-month). Assumptions stated beside each line: L4-class GPU ~\$0.80/hour;
reviewers ~\$3,000/month fully loaded, blended across vendor sites (varies ~5x by country); storage
nodes ~\$1,000/month.

| Item | Arithmetic | Monthly |
|---|---|---|
| Human review | 2,300 × \$3,000 | **≈ \$6.9M** |
| Classifier GPUs | 160 × \$0.80 × 730 h | ≈ \$93k |
| LLM pre-labels for the uncertain band | ~\$45/day input + ~\$15/day output (50 tokens × \$0.60/M) ≈ \$60/day (small-model prices, [39](39-llm-gateway.md)) | ≈ \$2k |
| Decode, frames, hashing (CPU) | images 14k/s × 20 ms + frames 62.5k/s × 5 ms ≈ 600 cores peak ÷ 0.6 ≈ 1,000 vCPU = 250 VMs × \$140 | ≈ \$35k (less where the video share runs inside the transcoder, 6.1) |
| Signals and decisions, hot | 2B × 300 B = 600 GB/day × 30 days × 3 replicas = 54 TB → ~20 nodes × \$1,000 | ≈ \$20k |
| Embeddings and cold logs | 1 TB/day embeddings × 30 days + 200 GB/day compressed logs, ~100 TB × \$0.023/GB | ≈ \$2.3k after a year |
| Total | | **≈ \$7.05M, ~98% people** |

**Levers, all measured in reviewer-hours:**

1. **Review once, apply many:** if 25% of human decisions are near-duplicates of decided items,
   clustering saves 25% × \$6.9M ≈ **\$1.7M/month**, and spares reviewers repeated exposure.
2. **Precision in the bands:** each 10% of uncertain-band items that a better (calibrated) model moves
   confidently into auto-action or no-action saves ~\$0.35M/month (the band is half the volume).
3. **Shorter handling time:** LLM pre-labels with rationale and highlighted spans, cluster context and
   policy snippets; 30 s → 24 s per decision is 20%, ~\$1.4M/month, if QA shows no accuracy loss.
4. **Better priority does not cut cost; it cuts harm.** Moving reviewer time to high-reach items
   reduces violating views at constant spend: the metric is prevalence, not the bill.

GPUs are ~1% of the cost: never trade reviewer-hours for GPU savings (e.g., don't downgrade a model
to save \$10k if it adds 1% to the 1M daily human decisions: 10k × 30 s ≈ 83 h/day ≈ 23
reviewers at section 2's ratios ≈ \$70k/month).

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Classify uploads, delete above a threshold | Severity tiers, hash matching, review queues, appeals | Defines success as prevalence and views-before-action; separates policy from law; designs for regulators and adversaries |
| Data & storage | Stores flags | Signals, cases, decisions with versions | Decision log as the legal record and the input to re-review, appeals and reporting; hash DB provenance |
| Scaling | More GPUs | Multi-index hash matching, multi-head models, cluster dedupe | Reviewer-hours as the scaling unit; wellbeing caps in the capacity plan; automation where base rates allow |
| Failure handling | Retries | Backfill from the item log, limited distribution on outage | Bad-model rollback with mass restore; crisis mode for viral events; hash-collision attacks |
| Cost / operability | GPU cost | Queue SLAs, QA sampling | Every lever priced in reviewer-hours; GPUs never traded against humans; vendor operations and wellbeing as design inputs |
| Evolution | Retrain the model | Thresholds per region and language, calibration per version | Policy versioning with re-score and restore; new laws as configuration; LLM reviewers for new policies, distilled later |

**Principal-only insights**

- **Optimise expected violating views prevented per reviewer-hour.** It unifies virality-aware
  priority, interim downranking, cluster decisions and where to automate; item counts optimise the
  wrong thing.
- **Precision is bounded by the base rate, so change the base rate.** Auto-action works where you
  concentrate the base rate (verified hashes, repeat offenders, trusted-flagger reports, clusters of a
  confirmed item), not by squeezing a general classifier.
- **Measure what users see, with confidence intervals.** Prevalence by stratified sampling, with a
  uniform stratum for the classifier's blind spot, is the only metric that is not moved by your own
  effort or by users' reporting habits.
- **The decision log is a legal artefact.** Regulation turned "we removed it" into "show the
  statement of reasons, the policy version, the appeal, and the aggregate report, reproducibly".
  Append-only, versioned, hash-chained.
- **Do not build** your own perceptual hash algorithm or CSAM database (use PDQ/PhotoDNA-class hashes
  and NCMEC and industry hash-sharing), and do not build a review workforce before the tooling that
  protects it. Build the parts that are yours: policy, thresholds, priority, enforcement and
  measurement.

---

## 13. Common mistakes and red flags

- "Train a classifier and remove everything above 0.5": ignores base rates; no review band; no
  per-policy or per-language thresholds.
- FIFO review queues; no deduplication of reports or near-duplicate content.
- Counting removals as the success metric; no prevalence estimate; no confidence intervals.
- Blocking uploads on the slow ML path (or the opposite: publishing at full reach when scanning is down).
- Treating perceptual hashes as exact (no Hamming threshold, no quality filter, no collision thinking).
- No policy or model version on decisions, so neither appeals nor re-review can be done correctly.
- Ignoring reviewer wellbeing, regional law, or appeals until asked.

---

## 14. Follow-up questions

1. Why not auto-remove everything the classifier scores above 0.9?
   <details><summary>Answer</summary>

   Because precision depends on the base rate. At 0.1% prevalence and 95% recall, even a 0.1% false
   positive rate gives under 50% precision. Auto-removal needs calibrated scores and a threshold whose
   measured precision on a fresh labelled sample meets the policy's bar (≥ 99% for severe actions),
   separately per language and region. Below that, send to review or apply a reversible interim action
   such as downranking.

   </details>

2. A terrorist attack is livestreamed and copies spread. What happens in the first hour?
   <details><summary>Answer</summary>

   Crisis mode: the first confirmed copy is hashed (frame and video hashes) and pushed to every matcher
   and to industry partners through hash sharing; the sync gate blocks re-uploads; near-dup clustering
   and embedding similarity catch edited variants, which go to a staffed severe queue with lowered
   thresholds for that cluster; search and recommendations suppress related terms. In 2019 Facebook said
   it removed 1.5 million copies of the Christchurch video in 24 hours, over 1.2 million at upload: the
   upload-time gate did most of the work.

   </details>

3. How do you decide the review order between a certain violation with few views and an uncertain one
   going viral?
   <details><summary>Answer</summary>

   Priority = probability × severity × expected views before action ÷ handling time. The viral item's
   expected views dominate (section 6.3: 30,000 vs 18 expected violating views), so it goes first, and
   it gets an interim downrank immediately. Deadlines (legal orders, SLAs) override through earliest-
   deadline-first, and aging guarantees the low-reach report is still answered within the long-tail SLA.

   </details>

4. How do you know if the system is getting better?
   <details><summary>Answer</summary>

   Prevalence per policy (stratified sample of views, with confidence intervals), views before action
   for actioned content, proactive rate and appeal overturn rate, read together. Removal counts alone
   are ambiguous. Compare model versions as experiments, not before/after anecdotes.

   </details>

5. How do you moderate in 40 languages?
   <details><summary>Answer</summary>

   Multilingual backbones, per-language calibration and thresholds, measured precision per language
   from QA samples, and reviewer queues by language skill. Low-resource languages get more human review
   and higher auto-action thresholds; LLM policy reviewers help bootstrap labels there. Measuring
   prevalence per language is what reveals where the model is weak.

   </details>

6. The hate-speech policy is tightened. What happens to existing content and to past strikes?
   <details><summary>Answer</summary>

   New version in the registry; heads retrained and recalibrated; live content re-scored from stored
   embeddings, with actions on what crosses the new line, prioritized by current views. Content posted
   before the change gets actions but **no strikes**. Decisions record the policy version, so appeals are
   judged against the right rule and transparency reports can separate the change from trends.

   </details>

7. Attackers add borders and mirror images to evade hash matching. What do you do?
   <details><summary>Answer</summary>

   Hash dihedral variants and centre crops at upload, strip uniform borders before hashing, and use
   embedding similarity for near-dup clustering, routing those matches to review rather than auto-block.
   Monitor match rates by transformation; evasion shows up as a falling match rate with a rising
   cluster size from the embedding side.

   </details>

8. How do you protect reviewers?
   <details><summary>Answer</summary>

   In the tool: blur and grayscale by default, audio off, click-to-reveal, never show a decided item
   again (cluster and hash decisions). In the scheduler: daily exposure caps per severe queue, rotation,
   breaks, and capacity plans that include them (caps triple the trained headcount per severe queue).
   In the organisation: counselling and the right to opt out of queues. Automate the most repetitive
   traumatic content first.

   </details>

9. A government orders removal of content that is legal under your policy and elsewhere.
   <details><summary>Answer</summary>

   Legal review of the order; if valid, geo-restrict in that jurisdiction only, record the order and
   legal basis on the decision, notify the user with a statement of reasons where allowed, and count it
   in the transparency report's government-request section. The policy registry separates global
   policy from per-jurisdiction rules so this is configuration, not code.

   </details>

10. How would this work for end-to-end encrypted messages?
    <details><summary>Answer</summary>

    The server cannot scan content. Options: user reports that include the reported messages with a
    cryptographic proof they were really sent (message franking, used by Facebook Messenger's encrypted
    chats), behavioural and metadata signals (account age, send rates, graph patterns), and on-device
    scanning, which is contested on privacy grounds (Apple withdrew its 2021 proposal). The trade-off is
    a policy decision about privacy versus detection, not an engineering detail.

    </details>

### Variants to practice

1. **Livestreams: harmful content must be stopped within seconds while the stream is live, with 100k concurrent streams.**

   <details><summary>What changes</summary>

   The unit becomes a segment, not an item: classify a frame every 2 s per stream, 100k ÷ 2 = 50k
   frames/s (close to section 2's video load), plus audio transcripts, in a streaming job with
   per-stream state ([`stream_processing`](../stream_processing/)). The decision that flips is the action:
   interrupting a stream is the only remedy, so a confident score cuts the stream or drops it from
   discovery immediately, and the review priority is current concurrent viewers rather than forecast
   views. Hash matching runs on segments against known violent content, and the stream recording is
   hashed the moment it is confirmed so re-uploads are blocked at the sync gate of 6.1.

   </details>

2. **A marketplace where the harms are scams and counterfeit goods, not graphic content.**

   <details><summary>What changes</summary>

   Content signals matter less than account and transaction signals: seller age, payment patterns,
   buyer complaints, price anomalies against the catalogue. Prevalence is measured per transaction or
   per unit of gross merchandise value instead of per view, with the same stratified sampling of 6.5
   ([`probabilistic`](../probabilistic/) `sampling.hpp`). The decision that flips is the unit of
   enforcement: act on seller clusters (shared devices, payment instruments) found by graph analysis,
   because one scammer runs hundreds of listings. Reviewer wellbeing caps relax, while reviewer
   expertise (brand authentication) becomes the scarce skill.

   </details>

3. **A generative-AI product must moderate both prompts and model outputs, at 3,500 calls/s with streaming.**

   <details><summary>What changes</summary>

   The pipeline moves inside the request path of [39](39-llm-gateway.md): input classification runs in
   parallel with prefill and output moderation runs on streamed windows of ~a sentence, so latency, not
   reviewer-hours, becomes the binding constraint. Human review covers only sampled conversations and
   appeals; prevalence is measured as the share of sampled conversations with a violating output.
   Hash matching shifts to outputs: hash generated images (PDQ) so a known-bad output is caught again,
   and keep a SimHash index of jailbreak prompts ([`probabilistic`](../probabilistic/) `minhash.hpp`) to
   cluster attack campaigns.

   </details>

4. **A startup with 5M DAU and a three-person trust and safety team.**

   <details><summary>What changes</summary>

   At 4 items per DAU (section 2's ratio), 20M items/day and the same 0.05% review rate give 10,000
   decisions/day × 30 s ≈ 83 reviewer-hours a day, ~20 people at section 2's staffing ratios, so three cannot keep up: buy before you build. Use hash-matching
   services and open-source tooling (industry hash lists through partnerships, an open-source
   hasher-matcher-actioner), vendor classifier APIs and an LLM policy reviewer, and raise auto-action
   thresholds only where measured precision allows. Keep the parts that do not scale down: a versioned
   decision log, appeals and a small stratified prevalence sample ([`observability`](../observability/)
   section 11 for SLOs on the queue), because regulators and app stores ask for them regardless of size.

   </details>

---

## 15. Real-world references

- **Hashes:** Microsoft and Dartmouth College, PhotoDNA (2009), donated to NCMEC for use against
  CSAM; Facebook open-sourced the PDQ photo hash and TMK+PDQF video hash (August 2019); Meta
  open-sourced Hasher-Matcher-Actioner (HMA), a deployable hash-matching service (December 2022).
- **Hash sharing:** the Global Internet Forum to Counter Terrorism (GIFCT, founded 2017 by Facebook,
  Microsoft, Twitter and YouTube) operates a shared hash database of terrorist content; NCMEC's
  CyberTipline receives reports of apparent CSAM from US providers; StopNCII.org (2021) lets people
  hash intimate images on their own device so participating platforms can block them without the
  images being uploaded.
- **Searching hashes:** Norouzi, Punjani and Fleet, *Fast Search in Hamming Space with Multi-Index
  Hashing*, CVPR 2012; Charikar, *Similarity Estimation Techniques from Rounding Algorithms*, STOC
  2002 (SimHash); Manku, Jain and Das Sarma, *Detecting Near-Duplicates for Web Crawling*, WWW 2007.
- **Attacks on perceptual hashing:** collisions for Apple's NeuralHash were published in August 2021,
  shortly after its model was extracted; Apple postponed and later abandoned its on-device CSAM
  detection plan.
- **Measurement:** Meta's Community Standards Enforcement Report defines prevalence as the estimated
  share of views of violating content, measured by sampling; YouTube introduced the Violative View
  Rate in 2021.
- **Prioritization:** Facebook described (2020) using machine learning to prioritize reported content
  for human review by virality, severity and likelihood of violation.
- **Crisis response:** Facebook's March 2019 update on the Christchurch attack: 1.5 million videos of
  the attack removed in the first 24 hours, over 1.2 million blocked at upload.
- **Reviewer wellbeing:** Casey Newton, *The Trauma Floor*, The Verge, 2019 (working conditions of
  contracted moderators); Facebook's 2020 settlement of \$52 million with content moderators over
  psychological harm.
- **Enforcement policy:** YouTube's Community Guidelines strike system (a warning, then strikes that
  expire after 90 days; three strikes in 90 days terminate a channel).
- **Law and principles:** the EU Digital Services Act (Regulation (EU) 2022/2065) and its DSA
  Transparency Database of statements of reasons (2023); the EU regulation on terrorist content online
  (Regulation (EU) 2021/784, one-hour removal orders); Germany's NetzDG (2017); the Santa Clara
  Principles on Transparency and Accountability in Content Moderation (2018, revised 2021).
- **Classifiers:** Jigsaw's Perspective API (2017) for toxicity scoring; Meta has described
  few-shot and multimodal integrity classifiers in engineering posts.

Related designs: [`09-web-crawler.md`](09-web-crawler.md) (near-duplicate detection),
[`27-instagram.md`](27-instagram.md) (the upload pipeline),
[`30-experimentation-platform.md`](30-experimentation-platform.md) (launching models as experiments),
[`35-logging-platform.md`](35-logging-platform.md) (the event log at scale),
[`39-llm-gateway.md`](39-llm-gateway.md) (moderating model inputs and outputs).
