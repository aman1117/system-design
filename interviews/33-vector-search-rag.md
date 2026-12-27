# Design a vector search / RAG retrieval platform

> **Asked at:** AI labs and AI-platform teams, cloud providers (managed search and vector services), Databricks, Elastic, vector-database companies, enterprise SaaS adding assistants (wikis, ticketing, code hosting) · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`search_geo`](../search_geo/) (HNSW/ANN, BM25, segments, distributed search), [`storage_engines`](../storage_engines/) (LSM segments, tombstones, compaction, column layout), [`partitioning`](../partitioning/) (tenant sharding, scatter-gather), [`blob_storage`](../blob_storage/) (content addressing, segments in object storage), [`security`](../security/) (ReBAC, tenant isolation, crypto-shredding), [`stream_processing`](../stream_processing/) (CDC, replayable logs), [`reliability`](../reliability/) (hedging, degradation)
> **Prerequisite reading:** sections 5–8 of [`search_geo/README.md`](../search_geo/README.md) (BM25, segments, scatter-gather; for vectors [§8.3 HNSW](../search_geo/README.md#83-hnsw-a-navigable-small-world-graph-with-a-skip-list-hierarchy), §8.4 IVF-PQ and [§8.5 filtered search](../search_geo/README.md#85-filtered-vector-search-pre-filter-post-filter-or-filter-during-traversal)) and [`search_geo/vector_search.hpp`](../search_geo/vector_search.hpp) (HNSW, IVF, filtered search, all measured against brute force); sections 6–8 of [`storage_engines/README.md`](../storage_engines/README.md) (LSM, tombstones); the companion ML repo's [`rag/`](https://github.com/aman1117/ml/tree/main/rag) folder, sections 4–11 (chunking, BM25, dense retrieval, IVF/PQ, RRF, reranking, retrieval metrics).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

You will design the retrieval layer that every assistant in a company calls before it asks a
language model anything: ingest documents from many sources, chunk and embed them, and answer
"the 8 most relevant passages this user is allowed to see" in tens of milliseconds, for
thousands of tenants and two billion chunks. The demo version is twenty lines of code. The
interview is about **memory math** (vectors are big), **authorization inside the index**
(post-filtering leaks or returns nothing), **freshness and deletes** in structures that hate
mutation, **model upgrades** that invalidate every vector you own, and proving with numbers
that retrieval is good enough.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: corpus, tenants, ACLs, freshness, query shape, quality bar | Authorization and freshness raised before "pick a vector DB" |
| 5–12 | Estimates: chunks, bytes per vector per encoding, QPS, embedding and rerank GPUs | Memory sets the index fleet, FLOPs set the reranker fleet |
| 12–17 | APIs (upsert, delete, retrieve with filters and a read-your-writes token), data model | Chunk ids that survive edits; index pinned to a model version |
| 17–27 | High-level design: ingest → chunk → embed → segments; query → hybrid → fuse → rerank | Two retrievers, one fusion, one reranker, one ACL contract |
| 27–42 | Deep dives: ANN choice and memory, tenants and filters, freshness and deletes, hybrid and rerank, re-embedding | Options tables with numbers, a reasoned choice each time |
| 42–45 | Evaluation, cost per million queries, evolution | recall@k vs exact, end-to-end quality, \$ per query |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Who calls it, and what do they do with the result? | An LLM prompt needs ~5–10 passages with citations, not a page of links; recall@10 matters more than precision@1 |
| How many tenants, and how skewed? | Partitioning strategy: one index per tenant vs one global index with a filter |
| Are there per-document permissions? | ACLs turn every query into a filtered search; leaking one chunk is a security incident |
| How fresh must new and edited documents be? | Seconds → streaming inserts into the index; hours → nightly rebuilds |
| How fast must deletes take effect, and physically disappear? | Tombstones for visibility in seconds; compaction and backups for GDPR in days |
| Keyword-heavy content (error codes, part numbers, names)? | Dense embeddings miss exact rare tokens; you need BM25 too |
| Can the embedding model change? | It will; every vector becomes invalid at once |
| What is "good enough" retrieval? | Without an eval set you cannot tell any two designs apart |

**Functional requirements:** connectors push or pull documents (wiki pages, tickets, files,
code, chat exports) with ACLs; the platform parses, chunks, embeds and indexes them; `retrieve`
returns the top k chunks for a query, restricted to one tenant and to what the calling user may
read, with optional metadata filters (source, date, type); hybrid lexical + dense retrieval,
fusion and reranking; upserts and deletes; re-indexing with a new embedding model without
downtime; evaluation hooks.

| Non-functional | Target | Why |
|---|---|---|
| Retrieval latency (hybrid + rerank) | p50 < 60 ms, p99 < 200 ms | It sits before the LLM's first token |
| Freshness | p95 < 60 s from upsert to retrievable; p99 < 5 min | "I just wrote it, why can't the assistant see it?" |
| Delete visibility / physical purge | < 60 s / < 30 days | Trust; GDPR erasure |
| Availability | 99.95%; degrade to BM25-only or unreranked | An assistant without retrieval hallucinates |
| ANN quality | recall@10 vs exact ≥ 0.95 on every shard | The index must not be the weak link |
| Isolation | zero cross-tenant results, ACL enforced | Security property, not a ranking feature |
| Durability | indexes rebuildable from the document store and logs | Indexes are derived data |

**Out of scope:** the LLM and prompt assembly ([24-llm-serving-platform.md](24-llm-serving-platform.md)),
connector authentication details, training the embedding model, web-scale crawling
([09-web-crawler.md](09-web-crawler.md)).

## 2. Back-of-the-envelope estimates

**Assumptions.** 20,000 tenants; 400 M documents averaging ~2,000 tokens, chunked into ~5
chunks of ~400 tokens: **2 B chunks**. Tenant sizes are Zipf-like: median ~20k chunks, largest
~150 M. Embeddings have 1,024 dimensions. 10 M daily users × 10 questions = 100 M questions/day,
1.5 retrieval calls per question (query rewriting, follow-ups); peak = 3x average. 2% of chunks
change per day (after content-hash dedup) plus ~20 M chunks/day of new-tenant onboarding.

**Queries**

```math
\frac{10^{8} \times 1.5}{86{,}400 \text{ s}} \approx 1{,}740 \text{ retrievals/s average}, \qquad \times 3 \approx 5{,}200 \text{/s peak}
```

Most tenants live on one shard, the largest on many: ~1.4 shards per retrieval → **~7,300
dense shard-queries/s and ~7,300 BM25 shard-queries/s at peak.**

**Bytes per vector** (1,024 dims) and the corpus per replica:

| Encoding | Bytes / vector | × 2 B vectors | Notes |
|---|---|---|---|
| float32 | 4,096 | **8.2 TB** | What the model outputs |
| float16 | 2,048 | 4.1 TB | Lossless enough for rescoring |
| int8 scalar quantization | 1,024 | 2.0 TB | Small recall loss, fixed by rescoring |
| PQ, 64 sub-quantizers × 8 bits | 64 | 128 GB | Cut the vector into 64 pieces of 16 numbers and store, for each piece, which of 256 typical pieces is closest (1 byte). Needs rescoring with full vectors |
| HNSW links, $M = 32$ | ≈ 293 | 0.59 TB | Paper's formula, below |

HNSW memory per element is $(M_{max0} + m_L \cdot M_{max}) \cdot 4$ bytes with
$M_{max0} = 2M$ and $m_L = 1/\ln M$ (Malkov and Yashunin, section 4.2.3, which also reports
60–450 B per element for typical $M$ between 6 and 48). Every layer keeps about one node in $M$ of the
layer below it, so the bottom layer holds nearly all links and $m_L$, the extra layers per node, is
small; the paper's value is on the safe side:

```math
(64 + 0.289 \times 32) \times 4 \approx 293 \text{ B} \qquad \Rightarrow \qquad \text{HNSW fp32: } 2 \times 10^{9} \times 4{,}389 \text{ B} \approx 8.8 \text{ TB of RAM per replica}
```

With int8 vectors the same graph needs $2 \times 10^9 \times 1{,}317 \text{ B} \approx 2.6$ TB.
A DiskANN-style index keeps only PQ codes in RAM (128 GB) and stores each node's fp16 vector
plus 64 neighbour ids ($2{,}048 + 256 + 4 = 2{,}308$ B) in one 4 KB SSD sector:
$2 \times 10^9 \times 4 \text{ KB} \approx 8.2$ TB of NVMe.

**Text and lexical index.** 400 tokens × ~4 bytes ≈ 1.6 KB per chunk: **3.2 TB of text**; a
BM25 index with positions at ~40% of the text ≈ 1.3 TB per replica.

**Embedding throughput.** A ~300 M-parameter encoder does one multiplication and one addition per
parameter: $2 \times 3 \times 10^8 = 6 \times 10^8$ FLOPs (an amount of work) per token. At an assumed
speed of 60 TFLOP/s effective on an A100-class GPU (~20% of bf16
peak, typical with padding and short sequences) that is **~10⁵ tokens/s per GPU**.

| Workload | Arithmetic | GPUs |
|---|---|---|
| Ingest (changes + onboarding) | (40 M + 20 M) chunks × 400 tokens = 24 B tokens/day ÷ 10⁵ ÷ 86,400 | 2.8 average, burst to 8 |
| Big onboarding (100 M chunks) | 40 B tokens ÷ (8 × 10⁵ tokens/s) | 14 h on 8 GPUs |
| Query embedding | 5,200/s × 32 tokens = 167k tokens/s; small batches run at ~30% efficiency | ~6 |
| Full re-embed on model upgrade | 2 B × 400 = 800 B tokens ÷ 10⁵ = 8 × 10⁶ GPU-s | 2,222 GPU-hours (22 h on 100 GPUs) |

**Reranking.** A cross-encoder reads (query, chunk) pairs: 32 candidates × (32 + 256) tokens =
9,216 tokens per retrieval.

```math
5{,}200 \times 9{,}216 \approx 4.8 \times 10^{7} \text{ tokens/s at peak}
```

A ~30 M-parameter cross-encoder ($6 \times 10^7$ FLOPs/token → ~10⁶ tokens/s/GPU) needs 48
GPUs at 100% (69 at 70%) at peak; a ~300 M-parameter one needs ten times that.

**So what?**

1. **Memory, not CPU, sets the index fleet.** 7,300 shard-queries/s at ~1 ms of CPU each is
   ~7 cores; holding 2 B vectors in RAM at fp32 is 8.8 TB per replica. Quantization and SSD
   graphs are the design, not an optimization.
2. **The reranker, not the index, is the largest compute line** (FLOP-bound, scales with
   candidates × tokens × QPS). Its size and candidate count are the main cost knobs.
3. **Query embedding needs more GPUs than steady-state ingest**, because it is latency-bound.
   Separate pools, or bulk ingest will hurt query p99.
4. **Re-embedding the whole corpus is a day of 100 GPUs**, cheap in dollars and expensive in
   coordination: plan migrations as a routine, not an emergency.
5. Tenant skew (median 20k chunks, largest 150 M) means one design does not fit all: the
   median tenant needs no ANN index at all (20k × 1 KB = 20 MB scans in ~2 ms).

## 3. API design

**Upsert a document** (from a connector; idempotent by `(doc_id, version)`):

```http
PUT /v1/tenants/acme/documents/confluence:SPACE-42:page-918273
Authorization: Bearer <service token for the acme connector>
Idempotency-Key: 6f1c...
If-Match: "41"
```

```json
{
  "version": 42,
  "source_uri": "https://wiki.acme.example/pages/918273",
  "title": "Payments runbook: refund failures",
  "content_ref": "blob://ingest/acme/7d3e...sha256",
  "mime_type": "text/html",
  "acl": {"principals": ["group:payments-eng", "group:sre", "user:alice"]},
  "attrs": {"source": "confluence", "space": "PAY", "updated_at": "2026-11-18T09:12:00Z"}
}
```

```json
{"doc_id": "confluence:SPACE-42:page-918273", "version": 42, "status": "accepted",
 "index_token": "acme/s0:118204"}
```

The body references a blob (uploaded with a presigned URL, [`blob_storage`](../blob_storage/))
rather than inlining megabytes. Stale versions (`version` ≤ stored) are acknowledged and ignored,
so connector retries and CDC replays are safe. `DELETE` takes the same path with
`"deleted": true`. Bulk onboarding uses `POST /v1/tenants/{t}/documents:bulk` with a manifest
and returns a job id.

**Retrieve:**

```http
POST /v1/tenants/acme/retrieve
Authorization: Bearer <product service token>
X-End-User: <signed principal token for user:alice>
```

```json
{
  "query": "why do refunds fail with error RF-409 after the ledger migration",
  "k": 8,
  "mode": "hybrid",
  "rerank": true,
  "filters": {"source": ["confluence", "jira"], "updated_after": "2026-01-01"},
  "index": "default",
  "min_index_token": "acme/s0:118204"
}
```

```json
{
  "results": [
    {"chunk_id": "c_9b1f...", "doc_id": "confluence:SPACE-42:page-918273", "doc_version": 42,
     "title": "Payments runbook: refund failures", "heading_path": "Errors > RF-409",
     "text": "RF-409 means the ledger entry ...",
     "citation": {"uri": "https://wiki.acme.example/pages/918273", "char_start": 1840, "char_end": 3410},
     "scores": {"bm25_rank": 1, "dense_rank": 4, "rrf": 0.0320, "rerank": 0.93}}
  ],
  "index_version": "acme/default@emb-v7",
  "stale": false,
  "partial": false
}
```

- **The end user is a signed token, not a string.** The platform resolves it to principals
  (user + groups) itself; a product bug cannot ask for "user: admin" by typing it.
- **`min_index_token`** gives read-your-writes: the shard waits up to ~2 s for its applied
  sequence to reach the token, then answers with `stale: true` rather than blocking.
- **`index_version`** names the embedding model behind the results: callers that cache scores
  or thresholds must invalidate them on change (section 6.5).
- `partial: true` when a shard of a large tenant missed its deadline. Errors: `403` for a
  principal outside the tenant, `429` with `Retry-After` per tenant quota, `422` for a filter on
  an unindexed attribute.

## 4. Data model and storage choice

```sql
-- Source of truth (sharded relational or KV store), partition key tenant_id
CREATE TABLE documents (
  tenant_id      BIGINT,
  doc_id         TEXT,
  version        INT,
  source_uri     TEXT,
  acl_principals BIGINT[],      -- groups and users allowed to read
  content_hash   BYTEA,         -- SHA-256 of normalized text
  chunker        TEXT,          -- e.g. 'structure-v3', part of the index identity
  deleted        BOOLEAN,
  updated_at     TIMESTAMP,
  PRIMARY KEY (tenant_id, doc_id));

CREATE TABLE chunks (
  tenant_id      BIGINT,
  chunk_id       BYTEA,         -- hash(doc_id, content_hash of the chunk)
  doc_id         TEXT,
  doc_version    INT,
  ordinal        INT,
  heading_path   TEXT,
  text           TEXT,          -- with contextual header: title + heading path
  token_count    INT,
  attrs          JSONB,         -- source, type, dates: filterable
  PRIMARY KEY (tenant_id, chunk_id));
```

| Structure | Where | Key / partition | Contents |
|---|---|---|---|
| Documents, chunks | Sharded DB | `tenant_id` | Text, ACLs, attributes; the truth for hydration and rebuilds |
| Embedding cache | Object storage + KV index | `(tenant_id, model_version, chunk content_hash)` | fp16 vectors; never shared across tenants |
| Index catalog | Strongly consistent store | `(tenant_id, index_name)` | Alias → index version (model, chunker, ANN params) → shards → segments |
| Vector segments | Object storage (truth) + RAM/NVMe on serving nodes | `(index_version, shard, segment_id)` | HNSW or Vamana graph, quantized vectors, local id → chunk id, tombstone bitmap |
| Lexical segments | Same pattern, Lucene-style | `(tenant, shard, segment)` | Inverted index with positions over chunk text |
| ACL bitmaps | Per segment | principal id | Roaring bitmap of local ids readable by that principal |
| Ingest log | Kafka, partitioned by `(tenant, shard)` | sequence number | Chunk upserts, deletes, ACL changes: replayable |

**Chunk ids that survive edits.** `chunk_id = hash(doc_id, chunk content_hash)`: an edit to one
paragraph changes one chunk id, deletes one, inserts one, and the other four chunks keep their
ids, vectors and cache entries. With structure-aware chunking the boundaries are headings, so
they do not shift when text above them changes (the same resynchronisation property as
content-defined chunking in [`blob_storage`](../blob_storage/) section 7).

| Access pattern | Rate (peak) | Structure | Cost |
|---|---|---|---|
| Dense retrieval | ~7,300 shard-queries/s | HNSW (hot) or Vamana on SSD (warm), per tenant | ~1–5 ms per shard |
| Lexical retrieval | ~7,300 shard-queries/s | BM25 segments | ~2–10 ms per shard |
| Hydration | 5,200/s × 32 chunks | Chunks table multi-get | One round trip |
| Chunk upsert/delete | ~700/s avg, bursts ~5,000/s | Ingest log → index writer | Append + tombstone |
| ACL change on a group | Rare, wide | Bitmap update per segment, re-verify at hydration | O(segments) |
| Re-embed / rebuild | Per migration | Backfill from chunks + cache | GPU-hours, hours of build |

## 5. High-level design

```mermaid
flowchart LR
    SRC["Connectors and CDC<br/>wiki, tickets, files, code"] --> IAPI["Ingest API<br/>idempotent upserts"]
    IAPI --> KQ["Ingest log<br/>Kafka by tenant, shard"]
    KQ --> PARSE["Parse and chunk workers<br/>structure-aware, content hash"]
    PARSE --> EMBI["Embedding pool: bulk<br/>large batches"]
    EMBI --> EC[("Embedding cache<br/>tenant, model, hash")]
    PARSE --> DOCS[("Documents and chunks<br/>source of truth")]
    EMBI --> IW["Index writers<br/>one per shard"]
    IW --> OBJ[("Object storage<br/>sealed segments")]
    IW --> HOT["Hot tier<br/>HNSW int8 in RAM"]
    IW --> WARM["Warm tier<br/>Vamana graph on NVMe<br/>PQ codes in RAM"]
    IW --> LEX["BM25 shards"]
    CL["Assistants and products"] --> RAPI["Retrieval API<br/>auth, quotas, routing"]
    RAPI --> EMBQ["Embedding pool: query<br/>small batches, low latency"]
    RAPI --> HOT
    RAPI --> WARM
    RAPI --> LEX
    RAPI --> FUSE["Fusion and ACL<br/>RRF, verify, hydrate"]
    FUSE --> RR["Reranker pool<br/>cross-encoder"]
    CAT["Index catalog<br/>aliases, placement"] --> RAPI
    EVAL["Eval service<br/>exact recall, labelled sets"] --> CAT
```

**Ingest path.** Connectors (or CDC from product databases, the pipeline in
[`search_geo`](../search_geo/) section 8) call the ingest API, which writes to a log partitioned
by `(tenant, shard)`. Parsers turn HTML/PDF/code into text with structure, chunk it, compute
content hashes, and look up the embedding cache: only chunks with new hashes are embedded. Index
writers apply upserts and deletes in log order to the shard's **mutable segment** and seal it into
an immutable segment uploaded to object storage; serving replicas download sealed segments and
replay the log from the segment's sequence number, so **a replica is a cache of the log plus
object storage** (the same contract as Earlybird shards in [22-search-engine.md](22-search-engine.md)).

**Query path.** The API authenticates, resolves the end user's principals, looks up the
tenant's index alias and shards, and embeds the query. Dense and BM25 retrieval run in parallel
on each of the tenant's shards with the ACL and metadata filters pushed down; the fusion stage
merges the lists with reciprocal rank fusion, hydrates the top 32 from the chunks table (which
re-verifies deletion and the current ACL), and the reranker orders them. The top k go back with
citations.

```mermaid
sequenceDiagram
    participant P as Assistant backend
    participant A as Retrieval API
    participant E as Query embedder
    participant D as Dense shards
    participant L as BM25 shards
    participant F as Fusion and hydration
    participant R as Reranker
    P->>A: retrieve q, k 8, user token, filters
    A->>A: verify token, principals = alice + 37 groups, tenant alias emb-v7
    A->>E: embed q with emb-v7, batch window 3 ms
    E-->>A: 1024-d vector
    par dense and lexical
        A->>D: ANN top 100, ACL bitmap, filters, deadline 40 ms
        A->>L: BM25 top 100, same filters, deadline 40 ms
    end
    D-->>A: 100 ids and distances
    L-->>A: 100 ids and scores
    A->>F: RRF over 2 lists, keep 32
    F->>F: multi-get 32 chunks, drop deleted or ACL-revoked
    F->>R: 30 pairs of query and chunk text
    R-->>F: relevance scores
    F-->>P: top 8 with citations, index_version emb-v7
```

```mermaid
sequenceDiagram
    participant C as Connector
    participant I as Ingest API
    participant K as Ingest log
    participant W as Chunk and embed workers
    participant X as Index writer shard s0
    participant Q as Query on shard s0
    C->>I: PUT doc v42, ACL, content ref
    I->>K: append upsert, seq 118204
    I-->>C: accepted, index_token s0:118204
    K->>W: parse, chunk into 5, hash
    W->>W: 4 hashes in cache, embed 1 new chunk
    W->>X: upsert 1 chunk, tombstone 1 old chunk id
    X->>X: insert into mutable segment, then publish applied seq 118204
    Q->>X: retrieve with min_index_token s0:118204
    Note over Q,X: applied seq is at least the token, so the new chunk is visible, typically 5-30 s after the PUT
```

## 6. Deep dives

### 6.1 The ANN index: HNSW vs IVF-PQ vs DiskANN, with memory math

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Flat (exact) scan | Score every vector, keep top k with a heap | Exact, trivial updates, filters free | $O(n \cdot d)$ per query | < ~50k vectors per tenant (most tenants) |
| **HNSW** in RAM | Layered proximity graph; greedy descent from a sparse top layer, beam search of width `ef` at layer 0 | ~95–99% recall@10 in ~1 ms; incremental inserts | Vectors + ~0.3 KB of links per vector in RAM; deletes are marks; builds are slow | Hot, latency-critical shards |
| IVF-PQ | k-means into `nlist` lists; probe `nprobe` lists; PQ codes (64 B) scored by lookup table; rescore a shortlist | Tiny memory (72 B/vector with the id); fast bulk builds | Recall depends on rescoring with full vectors; centroids go stale as data drifts; poor for small per-tenant indexes | Billions of vectors, batch-built, GPU search |
| **DiskANN** (Vamana on SSD) | Graph with long-range edges (α > 1) on NVMe; PQ codes in RAM guide a beam search; each hop reads one 4 KB sector holding the full vector and its neighbours | ~SSD price per vector; high recall with full-precision rescoring for free | ~tens of SSD reads per query; inserts need a fresh in-memory layer and merges | Large, cooler shards |

The companion repo measures the IVF trade-off on 100,000 vectors
([`rag/index.hpp`](https://github.com/aman1117/ml/blob/main/rag/index.hpp)): recall@10 0.78 at
`nprobe` 1 (about 125x faster than exact) and 0.97 at `nprobe` 64; PQ with 16 bytes per 128-d vector
alone gives recall 0.46, and rescoring its top 100 with exact vectors recovers 0.98. On uniform
random vectors IVF collapses (0.16 at `nprobe` 8): ANN works because embeddings are clustered.
The DiskANN paper reports > 5,000 queries/s with < 3 ms mean latency and 95%+ 1-recall@1 (the first
result is the true nearest neighbour for 95%+ of queries) on one
billion SIFT vectors on a 16-core machine with 64 GB of RAM; its Vamana graphs have a smaller
diameter (the number of hops between the two most distant nodes) than HNSW and NSG graphs, so a query
needs fewer sequential SSD reads.

**The decision is queries per gigabyte, not "which index is best".** Assume a memory-optimized
node (64 vCPU, 512 GB, local NVMe) at ~\$4.50/h with ~400 GB usable for index, and a
storage-optimized node (32 vCPU, 256 GB, 7.5 TB NVMe) at ~\$2.75/h serving ~2,000 queries/s
of 1,024-d DiskANN (an assumption: the paper's 5,000/s was 128-d). Per billion vectors per
replica:

```math
\text{HNSW int8: } \frac{1.32 \text{ TB}}{0.4 \text{ TB}} \approx 3.3 \text{ nodes} \times \$3{,}285 \approx \$10{,}800/\text{month, CPU to spare}
```

```math
\text{DiskANN: } \max\!\left(\frac{4.1 \text{ TB}}{7.5 \text{ TB}},\ \frac{Q}{2{,}000}\right) \text{ nodes} \times \$2{,}008 \ \Rightarrow\ \text{cheaper while } Q \lesssim 10{,}000 \text{ queries/s per billion vectors}
```

(The two prices are equal when $Q / 2{,}000 \times 2{,}008 = 10{,}800$, so $Q \approx 10{,}800$.)

Load is Zipf across tenants: assume the hottest 20% of vectors (400 M) take ~80% of the
queries. Then the hot fifth sees ~5,840 shard-queries/s on 0.4 B vectors (~14,600/s per billion,
above break-even: RAM wins) and the other 1.6 B see ~1,460/s (~900/s per billion, far below:
SSD wins).

**Choice: tier by heat, decided per shard from measured QPS/GB.** Tenants under ~50k vectors
are flat-scanned (packed many per node); hot shards run HNSW over int8 vectors in RAM with fp16
copies on local NVMe to rescore the top 100 (int8 alone loses a little recall; rescoring restores
it); everything else runs DiskANN-style. A weekly placement job moves shards across tiers. The
all-RAM fp32 alternative needs $8.8 / 0.4 = 22$ memory nodes per replica, 66 for three
replicas, ~\$217k/month for the index alone versus ~\$32k for the tiered design (section 11).
Parameters: HNSW $M = 32$, `efConstruction` 200, `ef` 100–200 tuned per shard to hold recall
≥ 0.95; DiskANN degree 64, beam width 4. The HNSW in
[`search_geo/vector_search.hpp`](../search_geo/vector_search.hpp) shows the knob you are tuning: on
3,000 clustered vectors, recall@10 goes from 0.74 at `ef` 10 (5.5% of brute-force distance
computations) to 0.98 at `ef` 80 (20%) and 0.998 at `ef` 160 (34%), and the paper's
neighbour-selection heuristic is what keeps tight clusters reachable (recall 1.00 vs 0.78 with
"the M closest").

### 6.2 Partitioning, multi-tenancy and filtered search

**Never one global index with a tenant filter.** The median tenant is 20k of 2 B vectors, a
selectivity of $10^{-5}$. Post-filtering a global top 100 returns nothing; filtered traversal
of a global graph walks millions of other tenants' nodes; deleting a tenant means editing a
shared graph. **Partition by tenant**, the "partitioned index" option, so the tenant filter
costs nothing and a tenant is a set of files you can place, encrypt, migrate or drop.

| Tenant size | Layout | Shards |
|---|---|---|
| < 50k vectors | Flat array per tenant, many tenants packed on a node | 1 (packed) |
| 50k – 50 M | One HNSW or Vamana graph per tenant | 1 |
| > 50 M | Hash of `doc_id` into shards of ≤ 50 M vectors, all chunks of a doc together | ⌈n / 50 M⌉, up to ~3 for the largest |

50 M vectors per shard is 66 GB of int8 HNSW in RAM or 205 GB of Vamana on SSD: a replica
recovers by downloading at ~1 GB/s in 1–4 minutes, and a rebuild is hours, not days. Placement
uses the fixed-partitions-many-per-node scheme of [`partitioning`](../partitioning/) section 6,
three replicas in three zones. Sharding by `hash(doc_id)` is document partitioning: each shard
returns its own top 100 and the merge is exact relative to the shards' answers, the same
argument as [22-search-engine.md](22-search-engine.md) section 6.1. Partitioning by vector cluster
(route the query to the shards whose centroids are near) cuts fan-out but creates hot shards and
loses recall at boundaries, the term-partitioning trap in a new form. DiskANN's answer is
different: it builds per-cluster graphs over *overlapping* k-means clusters (each point assigned
to its 2 closest of ~40 centers) and merges them into one graph, so queries still see one index.

**Filters inside a tenant: ACLs and attributes.** Let $s$ be the fraction of a tenant's chunks a
user may read and that match the filters. Only one candidate in $1/s$ is allowed, so post-filtering an
ANN result needs $k/s$ candidates on average:
for $k = 100$ and $s$ = 1%, ef ≥ 10,000, which is slower than a scan and still loses recall.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Post-filter | ANN top $k/s$, drop disallowed | Simple, any index | Empty pages when $s$ is small; leaks timing | $s \ge 0.5$ |
| **In-traversal filter** | Traverse the graph through all nodes, admit only allowed ones to the result heap; raise `ef` | Graph connectivity preserved | Cost grows as $s$ shrinks; recall drops below ~1–2% unless `ef` grows | $\sqrt{5k/n} \le s \lt 0.5$ (below) |
| **Pre-filter + exact** | Allowed-set bitmap → scan only those vectors | Exact; cost proportional to $s \cdot n$ | Bad for large allowed sets | Allowed set ≤ ~20k vectors, or $s \lt \sqrt{5k/n}$ |
| Partition by attribute | Separate indexes per value (per user, per space) | Free filter | Combinatorial explosion; duplicates | Few, coarse, stable values (tenant, language) |
| Filter-aware graph | Labels on graph nodes, edges kept per label (Filtered-DiskANN) | Good recall at low $s$ | Fixed label vocabulary; complex builds | Known categorical filters |

The module measures all three generic strategies on 3,000 vectors, $k = 10$, `ef` 40
([`search_geo/vector_search.hpp`](../search_geo/vector_search.hpp)):

| Selectivity | Post-filter: hits, recall, distances | In-traversal: recall, distances | Pre-filter + exact: distances |
|---|---|---|---|
| 50% | 10.0, 0.93, 370 | 0.98, 609 | 1,493 |
| 10% | 3.8, 0.38, 370 | 1.00, 1,890 | 277 |
| 2% | 0.5, 0.05, 370 | 1.00, 3,005 | 56 |

At 2% post-filtering returns half a result on average, in-traversal filtering is as expensive as
brute force over everything, and the exact scan of the allowed set is 54 times cheaper than
in-traversal. In general, in-traversal filtering must visit roughly $k/s$ nodes to meet $k$
allowed ones, whatever the corpus size, while the exact scan of a shard of $n$ vectors costs
$s \cdot n$ distance computations. A vector in a scan costs ~0.1 µs (1 KB read in order at ~10 GB/s), a
hop to a random node ~0.5 µs (a cache miss each time; both are assumptions to measure). The two costs
are equal at

```math
s \cdot n \times 0.1 = \frac{k}{s} \times 0.5 \qquad \Rightarrow \qquad s = \sqrt{5k/n}
```

For $k = 100$ that is 2.2% of a 1 M shard (22k vectors, 2 ms) but only 0.3% of a 50 M shard (160k
vectors, 16 ms). A smaller allowed set is cheaper to scan, a larger one cheaper to traverse.

**Choice: a planner per query.** Each segment keeps a roaring bitmap per principal (user or
group); a user's allowed set is the OR of ~40 group bitmaps intersected with the attribute
filter's bitmap, and its cardinality is known before searching. Three cases, and every query falls
into exactly one:

1. Allowed set ≤ 20k → exact scan (20k × 1 KB int8 = 20 MB, ~2 ms), perfect recall.
2. $s \ge 0.5$ → post-filter with 2.5x over-fetch (at $s$ = 50%, 200 candidates hold 100 allowed ones
   only about half the time, 250 more than 99.9% of the time).
3. Everything else → the cheaper one: exact scan if $s \lt \sqrt{5k/n}$, otherwise in-traversal
   filtering with `ef` scaled up. A fixed rule such as "traverse from 2%" leaves a hole here: 1% of a
   10 M shard is 100k vectors, too many for case 1 and too few for that rule.

The slowest query, at the crossing point of a 50 M shard, takes ~16 ms of the 40 ms deadline. On the
SSD tier the scan reads the PQ codes in RAM and rescores the best few hundred from disk. Lucene's
filtered vector search makes the same switch to an exact search when the filter is very
selective. **Defense in depth:** bitmaps are updated asynchronously when ACLs change, so hydration
re-checks every candidate against the document's current ACL in the source-of-truth store (the
relationship-based model and its "new enemy" consistency issue are in
[`security`](../security/) sections 7–9). A revoked user may get one fewer result, never a
revoked chunk.

### 6.3 Ingestion, freshness and deletes

**Chunking.** Options: fixed token windows with overlap; structure-aware (split on headings,
paragraphs, code blocks, table rows; merge small pieces to ~300–500 tokens); semantic splitting
at embedding-similarity drops; plus a **contextual header** (document title and heading path
prepended to the chunk text before embedding and BM25 indexing). The companion repo's ablation
([`rag/chunking.hpp`](https://github.com/aman1117/ml/blob/main/rag/chunking.hpp),
[`rag/retrieval_eval.hpp`](https://github.com/aman1117/ml/blob/main/rag/retrieval_eval.hpp))
found the spread between chunkers (0.04–0.13 recall@5) no wider than one confidence interval on
57 questions; a paired test even favoured crude fixed-size chunks for two of five retrievers, and none
of the clever ones. **Choice:** structure-aware chunks with contextual headers, not because they score
higher, but because they are cheap, stable under edits (chunk ids survive) and keep citations aligned to
sections; spend the effort on the eval set, not on chunker tuning. The chunker version is part of the index identity.

**Embedding service.** Two GPU pools: a query pool with a ~3 ms batching window and a reserved
share, and a bulk pool that sorts chunks by length to minimize padding and runs batches of
hundreds. Bulk onboarding of a 100 M-chunk tenant takes ~14 h on the 8-GPU bulk pool (section 2)
and never touches the query pool. The cache keyed by `(tenant, model_version, content_hash)`
skips unchanged chunks: an edit touching one of five chunks re-embeds 20% of the document.

**Making an index take writes.** Graph indexes dislike mutation: HNSW inserts are fine, but most
implementations delete by **marking** a node (it stays in the graph for navigation and is
filtered from results), and a Vamana graph on SSD cannot be edited in place cheaply.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Periodic full rebuild | Rebuild each shard every N hours, alias swap | Simple, optimal graphs | Hours of staleness, rebuild cost | Static corpora |
| In-place HNSW inserts + delete marks | Insert into the live graph; mark deletes | Seconds of freshness | Lock contention; dead nodes accumulate; graph quality drifts | Small, hot shards |
| **LSM of segments** | Mutable in-memory segment (flat, then small HNSW) + immutable sealed segments + per-segment tombstone bitmaps; background merges rebuild graphs | Seconds of freshness; sealed segments are immutable files in object storage; recovery = download + replay | Queries fan out over a few segments; merge CPU | Default |
| FreshDiskANN-style | In-memory temporary index for inserts + delete list + periodic streaming merge into the SSD graph | Same idea for the SSD tier | Merge I/O on large shards | Warm tier |

**Choice: an LSM tree whose "SSTables" are ANN segments**, exactly the structure of
[`storage_engines`](../storage_engines/) sections 6–7 and Lucene's segments in
[`search_geo`](../search_geo/) section 6. A write appends to the mutable segment (exact scan up
to ~100k vectors, then an HNSW built incrementally); at ~1 M vectors it seals, builds the
target index (HNSW or Vamana), uploads to object storage and is announced in the catalog. A
delete or update tombstones the old local id in its segment's bitmap (visible in < 1 s). Merges
combine small segments and drop tombstoned vectors; a segment is also rebuilt when tombstones
exceed ~20%, because dead nodes still cost distance computations during traversal and dilute
`ef`. Queries search ~3–6 segments per shard and merge top-k, which is cheap next to the GPU
stages.

**Freshness budget:** log ~0.1 s + parse/chunk ~1 s + embed (bulk pool queueing) ~2–20 s +
insert < 0.1 s ≈ **5–30 s typical**, inside the 60 s p95. Under an onboarding storm, per-tenant
fair queuing in the bulk pool stops one tenant's 100 M chunks from delaying everyone's edits.

**Deletes, in three layers** (as for posts in [22-search-engine.md](22-search-engine.md) section
6.5): tombstone bitmaps for speed; the hydration check against `documents.deleted` for truth;
merges for physical removal. For GDPR the physical guarantee also covers sealed segment files in
object storage (merges rewrite them; old versions are deleted after the 7-day rollback window),
the embedding cache, logs past retention, and eval sets. A forced merge job enforces the 30-day
purge for any segment holding a tombstone older than 21 days.

### 6.4 Hybrid retrieval, fusion and reranking

Dense retrieval matches meaning ("refund fails after migration" ≈ "ledger cutover broke
reversals"); BM25 matches exact rare tokens (`RF-409`, a customer name, a function name) that an
embedding blurs. The companion repo is a sobering example: on its 57 questions, BM25 reaches
recall@5 0.75, its small dense model 0.60, hybrid 0.72 and hybrid + rerank 0.77, with confidence
intervals about ±0.1 wide (1.96 × √(0.75 × 0.25 / 57) = 0.11). You need both retrievers and you need
an eval set to know whether either helps.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Dense only | ANN on embeddings | One index | Misses identifiers and rare terms | Pure semantic corpora |
| BM25 only | Inverted index | Cheap, exact, explainable | Misses paraphrase | Code and logs, first version |
| Weighted score sum | $\alpha \cdot \text{cos} + (1 - \alpha) \cdot \text{norm}(\text{BM25})$: cosine similarity and the BM25 score rescaled to 0–1 | One knob | BM25 scale varies per query; normalization is fragile | With careful calibration |
| **Reciprocal rank fusion** | $\sum_r 1/(60 + \text{rank}_r(d))$ | Uses ranks only; no tuning; robust | Ignores score gaps | Default first fusion |
| **Cross-encoder rerank** | Transformer reads query and chunk together, outputs relevance | Best precision at the top | FLOP-heavy: candidates × tokens | Top 32 after fusion |
| Late interaction (ColBERT) | Per-token vectors, MaxSim scoring | Between bi- and cross-encoder | ~One vector per token: tens of times the index | Specialized corpora |

**RRF in numbers** ([`rag/`](https://github.com/aman1117/ml/tree/main/rag) section 9): a chunk
ranked 1st by both lists scores $2/61 = 0.0328$; 1st in one and absent from the other scores
$1/61 = 0.0164$; ranked 3rd and 4th scores $1/63 + 1/64 = 0.0315$. Being found by both beats
being loved by one, without comparing a BM25 score of 14 with a cosine of 0.71. The constant 60 makes
that true: with plain $1/\text{rank}$, one first place (1.0) would beat 3rd and 4th (0.33 + 0.25).

**Reranker sizing is the cost decision.** Candidates and model size multiply directly:

| Reranker | Candidates | Tokens/retrieval | GPUs at peak (70% util) | Monthly at ~\$2.50/GPU-h, ~35 average |
|---|---|---|---|---|
| ~30 M params | 32 | 9,216 | 69 | ~\$64k |
| ~30 M params | 100 | 28,800 | 214 | ~\$200k |
| ~300 M params | 32 | 9,216 | ~690 | ~\$640k |
| None (RRF order) | 0 | 0 | 0 | \$0 |

The average pool is about half the peak pool. Load alone would allow a third (peak = 3x average: 23
GPUs), but scaling lags behind load and a reserve stays up.

**Choice:** RRF over top 100 from each retriever, a ~30 M-parameter cross-encoder on the top 32
(chunks truncated to 256 tokens), distilled from a larger teacher offline; skip reranking for
products whose eval shows no gain. Keep the reranker's raw score: calibrated relevance enables
abstention ("I could not find this") instead of feeding the LLM five irrelevant chunks. Add MMR
diversity only if near-duplicate chunks crowd the top 8.

### 6.5 Re-embedding on a model upgrade

Vectors from two models live in different spaces (each model invents its own axes, so the 1st number
of one has nothing to do with the 1st number of the other): a query embedded with model B against chunks
embedded with model A returns garbage with high confidence. Every index is therefore pinned to
`(embedding model, chunker version, ANN params)`, and a model change is a migration.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| In-place re-embed | Overwrite vectors gradually | No extra storage | Mixed spaces for days: silently broken retrieval | Never |
| **Dual index + backfill + alias swap** | Build index v8 next to v7 from the chunk store; dual-write new chunks to both; compare; swap alias | Safe, reversible, measurable | 2x index storage during migration; a backfill | Default |
| Per-tenant rolling migration | The same, one tenant cohort at a time | Peak extra storage ~10–20%, not 100% | Long tail of tenants on old model; two query embedders | Large platforms |
| Linear adapter old → new | Learn a mapping from old to new vector space | No re-embedding | Quality between the two models; a stopgap | Emergency, tiny budgets |
| Shorter vectors (Matryoshka-trained models) | Truncate dims, e.g. 3,072 → 1,024 | Choose memory vs quality per tier | Only for models trained that way | Controlling the memory bill |

**Cost.** Self-hosted: 2,222 GPU-hours × ~\$2.50 ≈ \$5,600 and ~22 h on 100 GPUs, plus graph
builds. Through a hosted embedding API at list prices announced in January 2024 (\$0.02 and
\$0.13 per million tokens for OpenAI's small and large third-generation models), 800 B tokens
cost ~\$16,000 or ~\$104,000. Either way the bigger costs are double index memory during the
migration (+\$20k/month for the hot tier if done all at once) and engineering attention.

**Choice: per-tenant rolling dual-index migration with gates.** (1) Backfill v8 for a cohort
from the chunks table (the text is the truth; vectors are derived), reusing nothing from v7.
(2) Dual-write new chunks through both embedders. (3) Gate: per-tenant labelled questions show
recall@10 non-inferior under a paired bootstrap (redraw the questions at random many times, compare
both indexes on the same draw, look at the spread of the difference), ANN recall ≥ 0.95, latency within
budget, and
an online interleaving test does not lose. (4) Swap the tenant alias; the query embedder follows
the alias atomically. (5) Keep v7 for 14 days for rollback, then delete. **Recalibrate
thresholds:** abstention cutoffs, "minimum similarity" filters and cached scores are model
specific; a new model with a different score distribution silently changes how often the
assistant says "I don't know".

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x corpus (20 B chunks) | Hot tier RAM (~5 TB/replica if the hot fraction holds) | Lower the hot fraction; int8 → PQ + rescoring in RAM; more SSD nodes; Matryoshka dims for warm |
| 10x queries (agents) | Reranker GPUs, query embedder, hot-tier share | Break-even shifts toward RAM (6.1); cache retrievals per (tenant, normalized query, index version) for short TTLs; smaller reranker |
| One tenant at 1 B chunks | Shard count (20) and fan-out tail | Hedged requests after the shard p95, deadlines, `partial` flag ([`reliability`](../reliability/)) |
| Many tiny tenants (1 M) | Per-index overhead, catalog size | Pack flat arrays; lazy-load cold tenants from object storage on first query (~100 ms penalty) |
| Multi-region and residency | EU tenants' text and vectors must stay in the EU | Tenants homed in a region; catalog per region; cross-region copies of segments only for DR within the same jurisdiction |
| Multimodal | Images, tables, audio | Separate per-modality indexes fused by RRF; same tenancy and ACL contract |

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Hot-tier replica dies | Health checks | Other two zones serve; replacement downloads segments + replays log | None; p99 bump |
| Warm-tier SSD slow (high load factor) | Per-node read latency, queue depth | Keep SSD at 30–40% load (the DiskANN paper's operating point); hedge to another replica | Rare `partial` |
| Embedding pool down | Error rate, queue age | Query: BM25-only mode; ingest: queue grows, freshness degrades | Lower quality, flagged |
| Reranker down or slow | Deadline misses | Return RRF order | Slightly worse ranking |
| Wrong model on query side | Canary queries per alias with known answers | Alias carries the model id; the embedder is chosen by alias, never by config | Prevented by design |
| ACL bitmap lag | Hydration drop rate | Hydration verifies current ACL; alert on drop-rate spikes | Fewer results, no leak |
| Tombstone build-up | Tombstone ratio per segment, recall probe | Forced merges | Latency creep if ignored |
| Bad chunker or parser deploy | Zero-result rate, eval regression in canary tenants | Staged rollout; chunker version in index identity; rebuild affected docs | Limited to canary |
| Poisoned document (prompt injection) | Content scanners, user reports | Mark retrieved text as untrusted data in prompts; quarantine sources | Contained |

## 9. Security, privacy and abuse

- **Tenant isolation is structural:** separate per-tenant indexes, tenant id in every key, path
  and log line; a query cannot name another tenant's index because routing comes from the
  verified token, not the request body. The negative control in
  [`security`](../security/) (row-level security without a tenant filter leaks) is the bug you
  are designing out.
- **Embeddings are sensitive data.** Text can be largely reconstructed from embeddings (Morris
  et al., 2023), so vectors get the same encryption, residency and deletion treatment as text.
  Per-tenant data keys with envelope encryption allow crypto-shredding of a tenant's segments
  and caches on offboarding ([`security`](../security/) section 12).
- **No cross-tenant dedup** of the embedding cache: "this content is already cached" is a
  side channel revealing that another tenant has the same document.
- **ACL correctness** as in 6.2; the end-user principal arrives signed; audit log of who
  retrieved which document ids (not texts) for compliance questions.
- **Prompt injection through documents:** retrieved chunks are untrusted input to the LLM;
  return them as data with provenance, and let the product decide what tools an answer may call.
- **Abuse:** per-tenant quotas (token buckets at the API and in the embedding pools), cost-based
  limits on `k` and filter complexity, scraping detection on bulk retrieval patterns.

## 10. Observability and SLOs

| SLI | SLO / alert |
|---|---|
| Retrieval latency p50/p99 per stage (embed, ANN, BM25, hydrate, rerank) | 60 / 200 ms end to end; burn-rate alerts |
| Freshness: canary doc upserted every minute per region until retrievable | p95 < 60 s; page at 5 min |
| Delete visibility: canary delete until absent | p99 < 60 s |
| ANN recall@10 vs exact, per shard, daily | ≥ 0.95; page below 0.90 |
| End-to-end recall@10 on labelled sets per product | No regression beyond the paired-bootstrap interval |
| Hydration drop rate (deleted or ACL-revoked candidates) | Baseline; spike = bitmap lag or bug |
| Tombstone ratio, segments per shard, merge backlog | Merge before 20% |
| Embedding queue age per tenant; GPU utilization per pool | Bulk must not starve queries |

**Evaluating ANN quality.** Each day, sample 200 recent queries per shard (inside the tenant's
boundary), compute the exact top 10 by brute force over the shard and compare with the index:
$200 \times 5 \times 10^{7} \times 1{,}024 \approx 10^{13}$ multiply-adds, a few CPU-minutes per
large shard. This is the brute-force-reference check that every module in this repo runs, in
production. **Evaluating the product.** recall@k (the share of the relevant chunks that made the top k)
and nDCG (a score from 0 to 1 that also rewards placing them near the top) on a labelled set of
several hundred
questions per product (with 57 questions one question is 1.8 points and intervals are ±0.1, as
the companion repo shows), answer faithfulness and citation correctness scored by an LLM judge
calibrated against human labels, and online signals: citation clicks, thumbs, "no answer" rate,
reformulation rate.

**Latency budget** (p50 / p99, ms): auth and routing 2 / 5; query embedding 8 / 25; dense and
BM25 in parallel 10 / 40; fusion + ACL 2 / 5; hydration 5 / 15; rerank 20 / 60; network and
serialization 5 / 20. Sum of p50s ≈ 52 ms. The sum of the p99s (170 ms) is **not a bound** on the
end-to-end p99: quantiles do not add. If each of the 7 stages independently has a 0.8% chance of a
300 ms stall (a GC pause, a cold segment), every stage's own p99 looks fine, yet
$1 - 0.992^7 \approx 0.055$, that is 5.5% of requests, hit a stall and the end-to-end p99 is above
300 ms; with each stage at exactly its p99 independently, $1 - 0.99^7 \approx 0.068$, so 6.8% of
requests touch at least
one stage's tail. So: (1) budget each stage at **p99.9** (7 stages × 0.1% ≈ 0.7% of requests
see any tail), (2) measure the **end-to-end** p99 as the SLI rather than inferring it, and (3)
**enforce** 200 ms with propagated deadlines (each call carries the remaining budget; ANN and
BM25 get 40 ms and return partial top-k on expiry), hedged requests to a second replica after
the stage's p95, and degradation (skip the rerank and return fused order, flagged, when less than
~60 ms remain) ([`reliability`](../reliability/) on deadlines and hedging).

## 11. Cost

Approximate on-demand list prices; committed-use discounts lower these 30–50%.

| Component | Arithmetic | \$/month |
|---|---|---|
| Hot tier (HNSW int8, 0.4 B vectors) | 527 GB/replica → 2 nodes × 3 replicas × \$4.50/h × 730 | ~19,700 |
| Warm tier (Vamana on NVMe, 1.6 B vectors) | 6.6 TB SSD/replica → 2 nodes × 3 × \$2.75/h × 730 | ~12,000 |
| BM25 shards | ~1.3 TB/replica × 3, ~6 nodes | ~6,000 |
| Chunk store (hydration) | ~4 TB × 3 replicas | ~6,000 |
| Object storage (segments, vectors, text, versions) | ~25 TB × \$23/TB | ~600 |
| Embedding GPUs (query + ingest) | ~10 average × \$2.50/h × 730 | ~18,300 |
| Reranker GPUs | ~35 average × \$2.50/h × 730 | ~63,900 |
| Ingest workers, Kafka, APIs, fusion | Estimate | ~15,000 |
| **Total** | | **~\$141,500** |

**Per million queries.** 1.5 × 10⁸ retrievals/day × 30 = 4.5 × 10⁹ per month:

```math
\frac{\$141{,}500}{4{,}500 \text{ million}} \approx \$31 \text{ per million retrievals} \qquad (\approx \$17 \text{ without reranking},\ \approx \$160 \text{ with a 300 M reranker})
```

**Put it next to the LLM.** A question sends ~6 chunks × 400 tokens + ~600 tokens of
instructions ≈ 3,000 input tokens to a model; at an assumed \$1 per million input tokens that is
\$3,000 per million questions, versus ~\$47 per million questions (1.5 retrievals) here. The
biggest cost lever this platform has is **precision at the top**: if better reranking lets the
product send 4 chunks instead of 6, it saves 800 tokens, ~\$800 per million questions on
generation, about 17 times what retrieval costs. Inside the platform, the levers are reranker
size and candidate count, the hot-tier fraction (each 100 M vectors moved from RAM to SSD saves
~\$3k/month across three replicas), and int8/PQ encodings.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | "Embed chunks, put them in a vector DB, top k" | Hybrid search, reranking, freshness and delete SLOs | Authorization and erasure as correctness properties; quality defined by an eval set before any design choice |
| Data & storage | One HNSW index | Quantization, segments, object storage as truth | Memory math per encoding; index identity = (model, chunker, params); vectors as derived, rebuildable, sensitive data |
| Scaling | More shards | Tenant partitioning, scatter-gather, filtered search by selectivity | Tiering by QPS/GB with a break-even; fan-out tails and placement as a weekly control loop |
| Failure handling | Replicas | Tombstones, merges, BM25-only degradation | Replica = segments + log replay; layered deletes; canaries for freshness, deletion and model/alias mismatch |
| Cost / operability | Absent | Node and GPU counts | \$ per million queries; reranker as the main compute line; retrieval precision as a generation-cost lever |
| Evolution | Absent | Re-embed when the model changes | Rolling dual-index migrations with gates and threshold recalibration as an annual routine |

**Principal-only insights**

- **Price the index per query per gigabyte.** RAM wins above roughly 10k queries/s per billion
  vectors, SSD below; with Zipf tenants both are true at once, so tier per shard and let a
  control loop move them. "Which vector database?" is the wrong first question.
- **The text is the truth; vectors are a cache with a version.** Pin every index to its model
  and chunker, keep text and chunker deterministic, and a model upgrade becomes a backfill plus an
  alias swap rather than an archaeology project.
- **Authorization lives inside retrieval.** Partition by tenant, filter by ACL with a
  selectivity planner, verify at hydration. Post-filtering is either a leak (if forgotten) or an
  empty page (if applied after ANN).
- **Retrieval is cheap next to generation.** Spend on precision (reranking, eval) because it
  shrinks prompts; at ~\$47 vs ~\$3,000 per million questions, a 10% context reduction pays for
  the platform several times over.
- **What not to build:** under ~10 M vectors per tenant and modest QPS, Postgres with pgvector or
  a managed search service with vector fields is enough; flat scans beat any index below ~50k
  vectors. Build a custom tiered platform only at billions of vectors or when cost per query and
  isolation demand it.
- **Org:** one platform team owns ingestion, indexes, embedder versions and the eval harness;
  product teams own their labelled sets and thresholds. Without that split, every product
  re-invents chunking and nobody can upgrade the model.

## 13. Common mistakes and red flags

- "Use a vector database" with no bytes-per-vector math, no tiering and no recall target.
- One global index with `tenant_id` as a post-filter (empty results or a leak).
- Dense-only retrieval for content full of identifiers; no BM25.
- Mixing vectors from two embedding models in one index, or a query embedder chosen by config
  instead of by the index alias.
- Re-embedding whole documents on every edit; chunk ids that change when text above them changes.
- Treating HNSW deletes as free: no tombstone accounting, no merges, no physical purge for GDPR.
- Measuring only ANN recall, or only "it looks good"; no labelled set, no confidence intervals.
- A shared embedding cache across tenants.
- Treating retrieved text as trusted instructions.

## 14. Follow-up questions

1. **Why not one HNSW index for all tenants with a `tenant_id` filter?**
   <details><summary>Answer</summary>

   The median tenant is $10^{-5}$ of the corpus: post-filtering returns nothing, and filtered
   traversal walks millions of foreign nodes. A shared graph also makes tenant deletion,
   encryption with per-tenant keys, residency and noisy-neighbour control hard. Partition by
   tenant; the filter becomes free and a tenant becomes a set of files.

   </details>

2. **How much RAM for 1 B 768-d vectors in HNSW with M = 16?**
   <details><summary>Answer</summary>

   Vectors: 768 × 4 = 3,072 B in fp32. Links: (2 × 16 + 16/ln 16) × 4 = (32 + 5.8) × 4 ≈ 151 B.
   Total ~3.2 KB × $10^9$ ≈ 3.2 TB per replica; ~0.92 TB with int8
   vectors. That is why you quantize, tier to SSD, or shard across many nodes.

   </details>

3. **When would you pick IVF-PQ over HNSW?**
   <details><summary>Answer</summary>

   When memory dominates and the index is batch-built: billions of vectors, low QPS per vector,
   GPU search, or a tight RAM budget (72 B per vector with the id). HNSW wins for streaming
   inserts, small and medium per-tenant indexes, and high recall at low latency. IVF's centroids
   also go stale as the data drifts, so it needs periodic retraining.

   </details>

4. **A user deleted a document. How do you guarantee it never appears again?**
   <details><summary>Answer</summary>

   Three layers: a tombstone in each segment's bitmap within a second; hydration checks the
   source-of-truth `deleted` flag on every candidate, so even a lost event cannot leak; merges
   physically remove vectors, and a forced merge enforces the 30-day purge, including segment
   files in object storage, the embedding cache and old versions past the rollback window.

   </details>

5. **How do you know your ANN index is good enough in production?**
   <details><summary>Answer</summary>

   Measure it against exact search: daily, per shard, brute-force the true top 10 for a sample
   of real queries and compute recall@10 of the index; alert below 0.95. Tune `ef` per shard.
   Separately measure end-to-end retrieval quality on labelled questions, because a perfect ANN
   over bad chunks is still bad.

   </details>

6. **Why reciprocal rank fusion rather than adding the scores?**
   <details><summary>Answer</summary>

   BM25 scores are unbounded and their scale changes per query; cosine lives in [−1, 1] and
   shifts per model. RRF uses ranks only, needs no calibration, and rewards documents found by
   both retrievers ($2/61$ beats $1/61$). A learned reranker on top recovers what RRF throws away.

   </details>

7. **"I just uploaded the doc and the assistant can't find it." What is your design's answer?**
   <details><summary>Answer</summary>

   The upsert returns an `index_token` (shard, sequence). The product passes it as
   `min_index_token`; the shard waits up to ~2 s for its applied sequence to reach it, else
   answers with `stale: true` so the product can say "still indexing". Typical end-to-end
   freshness is 5–30 s, dominated by embedding queueing.

   </details>

8. **After upgrading the embedding model, offline recall improved but users say the assistant
   refuses to answer more often. Why?**
   <details><summary>Answer</summary>

   Thresholds calibrated on the old model's score distribution (minimum similarity, abstention
   cutoffs) now cut differently. Recalibrate thresholds per index version on the labelled set, and
   ship them with the alias swap. Also check that the eval set represents the products' real
   query mix.

   </details>

9. **p99 doubled after a large tenant onboarded. Where do you look?**
   <details><summary>Answer</summary>

   Query embedding pool starved by bulk embedding (pool isolation broken); hot-tier node memory
   pressure from segment builds or a placement mistake; SSD load factor above ~40% on the warm
   nodes hosting the tenant; a tenant with many shards adding fan-out tail; merge backlog with
   many small segments. Per-stage latency and per-tenant queue age localize it in minutes.

   </details>

10. **How would you cut this platform's cost in half?**
    <details><summary>Answer</summary>

    The reranker is ~45% of the bill: distil to a smaller model, rerank 16–24 candidates for
    products where eval shows no loss, skip it where it does not help. Then move more shards to
    SSD (re-run the QPS/GB break-even), use PQ with rescoring in the warm tier, and buy committed
    capacity. Do not cut the eval harness: it is what tells you which cuts are free.

    </details>

11. **Does int8 quantization hurt quality?**
    <details><summary>Answer</summary>

    Slightly, on the ANN candidate order; rescoring the top ~100 with fp16 vectors from local
    NVMe restores the final ranking, which the daily exact-recall probe verifies. PQ loses much
    more (the companion repo: 0.46 alone, 0.98 after rescoring 100), so it always needs a rescoring
    step.

    </details>

### Variants to practice

1. **The corpus grows to 50 billion chunks (web-scale), with the same query rate.**

   <details><summary>What changes</summary>

   Queries per gigabyte fall 25x, so the break-even of 6.1 moves almost everything to SSD: int8
   HNSW would need $5 \times 10^{10} \times 1.3 \text{ KB} = 65$ TB of RAM per replica, while a
   Vamana tier needs ~205 TB of NVMe plus 3.2 TB of PQ codes in RAM. The decision that flips is
   "hot tier by default": now the RAM tier only holds a small, query-weighted head, and the warm
   tier's bottleneck becomes SSD IOPS and build time. You also stop partitioning only by tenant:
   web data has one giant "tenant", so you need many shards with fan-out control, or the
   DiskANN-style overlapping-cluster build so a query still sees one graph
   ([`search_geo`](../search_geo/), [`blob_storage`](../blob_storage/) for segment storage).

   </details>

2. **The corpus is email and direct messages: every user can read only their own 0.01% of the tenant.**

   <details><summary>What changes</summary>

   Selectivity $s = 10^{-4}$ makes post-filtering useless and in-traversal filtering slower than a
   scan, so the decision that flips is the partition key: partition by user (or mailbox), not by
   tenant. A median mailbox of ~50k chunks is 50 MB of int8 vectors, an exact scan in ~5 ms with
   no ANN index at all; only the largest mailboxes get a per-user HNSW. Shared threads become a
   fan-out-on-write problem (copy the chunk to each participant's partition) or a two-index merge
   ([`partitioning`](../partitioning/) section 13 on tenant and user sharding;
   [`security`](../security/) for the ACL model).

   </details>

3. **An agent framework issues 20 retrievals per question instead of 1.5.**

   <details><summary>What changes</summary>

   Retrievals rise ~13x to ~70k/s at peak. The bottleneck moves from memory to FLOPs and CPU:
   the reranker would need ~900 GPUs at 32 candidates, and the hot share of shards crosses the
   RAM break-even (6.1), so more tenants move into RAM. The decision that flips is "rerank every
   retrieval": agents' intermediate lookups often need only RRF order, with reranking reserved for
   the final context assembly; and a short-TTL cache keyed by (tenant, normalized query, index
   version, principal set) absorbs repeated sub-queries. Per-tenant quotas in tokens of rerank work,
   not requests, keep one agent from starving others ([`reliability`](../reliability/)).

   </details>

4. **Chat messages must be retrievable within 1 second of being sent.**

   <details><summary>What changes</summary>

   The freshness budget of 6.3 (5–30 s, dominated by embedding queueing) is now 30x too slow. The
   decision that flips is "a chunk is retrievable once it is embedded": index the text into the
   BM25 mutable segment immediately (milliseconds, as in Earlybird's single-writer segments in
   [`search_geo`](../search_geo/) section 6), make the message retrievable lexically at once, and
   add its vector when the query-priority embedding pool returns (~50 ms). Messages are short, so
   one message is one chunk and embedding is cheap per item; the bottleneck becomes per-shard write
   rate into the mutable segment, which you size like a stream processor
   ([`stream_processing`](../stream_processing/)).

   </details>

## 15. Real-world references

- **Malkov and Yashunin, *Efficient and robust approximate nearest neighbor search using
  Hierarchical Navigable Small World graphs* (arXiv 2016; IEEE TPAMI):** the layered graph,
  $m_L = 1/\ln M$, $M_{max0} = 2M$, the neighbour-selection heuristic, and the memory formula used
  in section 2.
- **Subramanya et al., *DiskANN: Fast Accurate Billion-point Nearest Neighbor Search on a Single
  Node* (NeurIPS 2019, Microsoft Research):** Vamana graphs with α > 1, PQ codes in RAM, full
  vectors and neighbour lists in one SSD sector, beam search; a billion points on a 64 GB
  workstation; merged indexes over overlapping k-means clusters.
- **Singh et al., *FreshDiskANN* (2021)** and **Gollapudi et al., *Filtered-DiskANN* (WWW 2023):**
  streaming inserts and deletes with an in-memory layer and merges; filter-aware graphs.
- **Jégou, Douze and Schmid, *Product Quantization for Nearest Neighbor Search* (IEEE TPAMI
  2011)** and **Johnson, Douze and Jégou, *Billion-scale similarity search with GPUs* (2017,
  FAISS):** PQ, IVF-ADC and GPU search at a billion scale.
- **Huang et al., *Embedding-based Retrieval in Facebook Search* (KDD 2020):** embedding retrieval
  served next to boolean term matching in a production search system, with quantized ANN.
- **Lewis et al., *Retrieval-Augmented Generation for Knowledge-Intensive NLP Tasks* (NeurIPS
  2020)** and **Karpukhin et al., *Dense Passage Retrieval* (EMNLP 2020):** the RAG pattern and
  dual-encoder retrieval.
- **Cormack, Clarke and Büttcher, *Reciprocal Rank Fusion outperforms Condorcet and individual
  Rank Learning Methods* (SIGIR 2009);** **Nogueira and Cho, *Passage Re-ranking with BERT*
  (2019);** **Khattab and Zaharia, *ColBERT* (SIGIR 2020):** fusion and reranking.
- **Kusupati et al., *Matryoshka Representation Learning* (NeurIPS 2022):** embeddings that can be
  truncated to fewer dimensions, the memory lever in 6.5.
- **Morris et al., *Text Embeddings Reveal (Almost) As Much As Text* (EMNLP 2023):** embedding
  inversion; why vectors are sensitive data.
- **The companion ML repo, [`rag/`](https://github.com/aman1117/ml/tree/main/rag):** chunking,
  BM25, contrastive dense retrieval, IVF and PQ measured, RRF, a cross-feature reranker and
  retrieval evals with bootstrap intervals; the numbers quoted in 6.1, 6.3 and 6.4.

Related designs: [22-search-engine.md](22-search-engine.md) (segments, scatter-gather, layered
deletes), [24-llm-serving-platform.md](24-llm-serving-platform.md) (the generation side),
[08-typeahead.md](08-typeahead.md), [29-recommendation-system.md](29-recommendation-system.md)
(two-tower retrieval and ANN for candidates).
