# Design a ChatGPT-scale LLM inference platform

> **Asked at:** OpenAI/Anthropic-like labs, Google, Microsoft (Azure OpenAI), Meta, AWS (Bedrock), Databricks, NVIDIA · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`reliability`](../reliability/), [`networking`](../networking/), [`caching`](../caching/), [`observability`](../observability/), [`messaging`](../messaging/), [`estimation`](../estimation/), [`architecture`](../architecture/)
> **Prerequisite reading:** the companion ML repo's [serving module](https://github.com/aman1117/ml/tree/main/serving) sections 1–5 (TTFT/TPOT, the KV cache, memory-bound decode, continuous batching, PagedAttention); [`reliability`](../reliability/) sections 6, 8–9 (admission control, rate limiting); [`networking`](../networking/) sections 7–9 and 13 (load balancing, consistent hashing with bounded loads, SSE)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

The companion ML repo builds the **engine**: continuous batching, a paged KV cache,
quantization, speculative decoding. This interview is about the **platform** around thousands of
such engines: how many GPUs you need for a token mix, where to route a request so its prefix is
already cached, who gets admitted when GPUs are full, how tokens stream back, how a new model
version reaches the fleet, and how every token is billed. The unit of everything is
**tokens per second at an SLO**, not requests per second.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: chat app vs API, models, tiers, context length, SLOs (TTFT, TPOT) | You speak in tokens, not requests |
| 5–12 | Estimates: tokens/s in and out, GPU-seconds per request, fleet size, \$ per million tokens | Memory-bound decode, the batch/TPOT trade-off |
| 12–17 | API (streaming, usage), data model (quotas, usage ledger, model registry) | SSE, idempotency, metering |
| 17–25 | High-level design: gateway → admission → global router → cluster router → engines | Control plane vs data plane |
| 25–40 | Deep dives: capacity, KV-aware routing, admission and rate limits, rollout, metering | Numbers behind each choice |
| 40–45 | Failures, safety, cost levers, multi-region | Utilization, blast radius, what not to build |

---

## 1. Clarify the problem

**Ask:** *Consumer chat, developer API, or both?* (Both: chat needs streaming and free-vs-paid
fairness; the API needs per-org quotas, pinned versions and exact billing.) *Which models?* (A
70B-class flagship and an 8B-class small model.) *Context length?* (Up to 128k: long prompts are
a separate capacity class.) *Latency targets?* (TTFT and TPOT, per tier.)

**Functional requirements**

1. `POST /v1/chat/completions`, streaming (SSE) and non-streaming.
2. Multiple models, pinned dated versions, aliases (`flagship-latest`) that move on rollout.
3. Tiers: free, paid consumer, API tiers with requests-per-minute (RPM) and tokens-per-minute
   (TPM) limits, enterprise reserved throughput, an asynchronous batch tier.
4. Usage metering and billing per org; prepaid credits and spend limits; safety filtering.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| TTFT (time to first token) | p95 < 1 s for prompts ≤ 4k tokens (paid interactive); < 3 s free | A blank box feels broken |
| TPOT (time per output token) | p95 < 50 ms (20 tokens/s, faster than people read) | Smooth streaming |
| Availability | 99.9% of requests without 5xx (429s from limits excluded) | Main product path |
| Billing accuracy | ≥ 99.99% of tokens billed exactly once | Money |
| Data handling | Zero-retention option; residency (EU traffic stays in EU) | Enterprise contracts |
| Rollout safety | New model versions canaried; rollback in minutes | Model changes are the riskiest deploys |

**Reading the targets:** p95 < 1 s means that 95 of every 100 requests get their first token in less
than 1 s. 99.9% allows 1 failed request in 1,000.

**Out of scope:** training, the inference kernels themselves, retrieval/tools orchestration
(mention), the chat UI.

---

## 2. Back-of-the-envelope estimates

**Traffic assumptions:** 100M DAU × 10 requests/day; average prompt 2,000 tokens (system prompt +
history + message), average output 400 tokens; peak/average = 3.

- Requests: 10⁹ ÷ 86,400 = **11.6k req/s**, peak **35k req/s**.
- Output tokens: 11.6k × 400 = **4.6M tokens/s**, peak **14M tokens/s**.
- Input tokens: 11.6k × 2,000 = **23M tokens/s**, peak **70M tokens/s**; with a 50% prefix-cache
  hit rate, 35M tokens/s of real prefill at peak.

**Model and hardware assumptions:** a 70B-class dense model with grouped-query attention
(80 layers, 8 KV heads, head dim 128, as LLaMA-2-70B), FP8 weights (70 GB), fp16 KV cache. A
**replica** = 4 × H100 SXM (80 GB HBM3 each, 3.35 TB/s each) with tensor parallelism 4.

- KV per token: 2 (key and value) × 80 layers × 8 KV heads × 128 numbers per head × 2 bytes per
  number = **327,680 bytes ≈ 0.33 MB** (the formula from the
  [ML repo serving module](https://github.com/aman1117/ml/tree/main/serving), section 2). While it
  runs, a conversation holds 2,200 tokens on average (the 2,000 of the prompt, plus half of the 400
  that the answer grows to) = **0.72 GB** of KV.
- HBM per replica: 320 GB − 70 GB weights − ~30 GB activations/fragmentation = **220 GB of KV** =
  220 GB ÷ 327,680 B ≈ **670k tokens** ≈ 300 concurrent 2,200-token sequences.

**Decode is memory-bound** (ML repo section 2): every step reads all weights plus every running
sequence's KV. With replica bandwidth 4 × 3.35 = 13.4 TB/s and an assumed 55% achieved:

```math
t_{\text{step}}(B) \approx \frac{70\ \text{GB} + B \times 0.72\ \text{GB}}{0.55 \times 13.4\ \text{TB/s}}
```

| Batch $B$ | Bytes per step | Step = TPOT | Tokens/s per replica | \$/M output tokens at \$10/replica-hour |
|---|---|---|---|---|
| 32 | 93 GB | 12.6 ms | 2,540 | \$1.09 |
| 128 | 162 GB | 22 ms | 5,800 | \$0.48 |
| 256 | 254 GB | 34.5 ms | 7,400 | \$0.37 |

(Each weight takes part in one multiplication and one addition per token, so at $B = 256$ the
matmuls are 2 × 70 × 10⁹ × 256 ≈ 36 TFLOP per step, ~11 ms at 40% of FP8 peak. A step takes the
longer of the two times, here 34.5 ms for memory against 11 ms for arithmetic: still memory-bound.
The \$10/replica-hour is an assumed \$2.50 per H100-hour.) **Bigger batches are cheaper per token
but slower per user**: you choose the largest batch whose TPOT meets the tier's SLO. Planning point:
$B = 128$, ~1,450 output tokens/s per GPU.

**Prefill is compute-bound:** 2 × 70 × 10⁹ = 140 GFLOP per token; at 40% of the H100's 1,979 dense
FP8 TFLOP/s ≈ 790 TFLOP/s → **5,650 tokens/s per GPU**, 22,600 per replica. (NVIDIA's headline 3,958
FP8 TFLOP/s assumes 2:4 structured sparsity; dense inference gets half.) A 2,000-token uncached
prompt on an idle replica: 2,000 ÷ 22,600 ≈ **90 ms** of TTFT. The 140 GFLOP ignores attention. In
each of the $L$ layers, the token at position $i$ is compared with the $i$ tokens before it
($2 \cdot d_{\text{model}} \cdot i$ FLOP) and mixes their values ($2 \cdot d_{\text{model}} \cdot i$
more). So attention adds $4 \cdot L \cdot d_{\text{model}} \cdot i$ FLOP ($L = 80$,
$d_{\text{model}} = 8{,}192$): ~2.6 GFLOP at an average position of 1,000 (2%), but ~157 GFLOP at an
average position of 60,000, i.e. a 120k-token prompt costs **twice** per token. (The average
position is half the prompt length $n$, so the attention of a whole prompt grows like $n^2$.)

**Fleet size: a range, because prefill and decode share the GPU.**

- Naive sum (no overlap): prefill 1,000 uncached tokens ÷ 5,650 = 0.18 GPU-s; decode 400 ÷ 1,450 =
  0.28 GPU-s; total ≈ 0.45 GPU-s per request. Peak: 35k × 0.45 = 15,800 GPUs busy; at a 70% target
  utilization (bursts, failures, rollouts) ≈ **22,600 GPUs**. This double-counts prefill.
- With **chunked prefill**, prefill tokens ride in the decode steps' idle compute. A decode step
  at $B = 128$ takes 22 ms, in which a replica could do 4 × 790 TFLOP/s × 22 ms ≈ 70 TFLOP but
  decode uses only 2 × 70 × 10⁹ × 128 ≈ 18 TFLOP. The spare ~52 TFLOP is ~370 prefill tokens per
  step (at 140 GFLOP each) without lengthening the memory-bound step: ~16,800 prefill tokens/s
  per replica. Demand per replica is 5,800 output tokens/s ÷ 400 = 14.5 req/s × 1,000 uncached
  tokens = 14,500 prefill tokens/s, **86% of the free budget**. So the lower bound is decode
  alone: 35k × 0.28 = 9,800 GPUs busy → **~14,000 GPUs** at 70%.
- **Plan ~16,000 GPUs (~4,000 replicas), range 14,000–22,600**: prefill fits at the mean, but
  bursts, TTFT-driven prefill priority and long prompts (whose attention doubles the FLOPs per
  token) spill past the free budget and stretch steps. Load tests at the real mix move the number
  inside the range (section 6.1).
- Average: 11.6k req/s needs ~3,250–5,200 GPUs busy → **average fleet utilization ≈ 23%** at
  either end of the range.
- Concurrent streams (Little's law: number open = arrivals per second × seconds each one stays
  open): 35k req/s × (0.5 s TTFT + 400 × 25 ms) ≈ 35k × 10.5 s ≈ **370k open SSE streams** at peak.

**So what**

1. **Tokens, not requests, size the fleet**, and output tokens dominate: on its own an uncached
   input token costs ~0.18 ms of GPU vs ~0.7 ms per output token (~4x), and with chunked prefill
   most input tokens ride free in decode steps until the prefill budget is exhausted: price and
   plan them apart.
2. **The batch size is the cost knob** and TPOT is its constraint: 32 → 256 cuts \$/token ~3x.
3. **KV memory is the binding resource** (300 sequences per replica): admission, preemption and
   routing are all KV-cache management.
4. **Prefix caching is worth about a quarter of the fleet** (deep dive 6.2) if routing keeps
   conversations where their KV lives: it is what keeps prefill inside the free budget.
5. **The trough is the biggest waste**: 23% average utilization; fill it with batch and offline work.

---

## 3. API design

```http
POST /v1/chat/completions
Authorization: Bearer sk-org_42...
Idempotency-Key: 5d1f...                      # optional; retries return the stored result
{ "model": "flagship-2026-10-01", "stream": true, "max_tokens": 1024, "temperature": 0.7,
  "messages": [{"role": "system", "content": "You are..."}, {"role": "user", "content": "..."}],
  "user": "end-user-hash-91", "metadata": {"conversation_id": "c_7Hq"} }
```

Streaming response (`Content-Type: text/event-stream`; one event per few tokens):

```text
id: 1
data: {"id":"req_9x2","model":"flagship-2026-10-01","choices":[{"delta":{"content":"The"}}]}

id: 2
data: {"id":"req_9x2","choices":[{"delta":{"content":" answer is"}}]}

: keep-alive

id: 87
data: {"id":"req_9x2","choices":[{"delta":{},"finish_reason":"stop"}],
       "usage":{"prompt_tokens":2048,"cached_prompt_tokens":1536,"completion_tokens":412}}

data: [DONE]
```

- **Errors:** `400` (context too long), `401/403`, `429` with `Retry-After` and
  `x-ratelimit-remaining-tokens`; `503` overloaded; mid-stream failures arrive as an `error`
  event (the status was already `200`).
- **Batch tier:** `POST /v1/batches {"input_file_id": "...", "completion_window": "24h"}`: cheaper
  because it runs in the trough. **Reserved:** `POST /v1/deployments {"model": "...", "units": 20}`.
- **Resume (chat app):** `GET /v1/responses/req_9x2/stream` with `Last-Event-ID: 2` (section 5).

---

## 4. Data model and storage choice

```text
model_registry  (SQL)   model_id, version, alias, weights_uri, sha256, quantization, tp_degree,
                        max_context, status ENUM(shadow, canary, live, deprecated), rollout_pct
orgs / api_keys (SQL)   org_id, tier, rpm_limit, tpm_limit, spend_limit_usd, residency, retention
reservations    (SQL)   org_id, model_id, region, units, start, end
rate buckets   (in-memory per region, synced)  key org_id#model -> tokens, last_refill
usage_events   (log)    request_id (dedupe key), org_id, model_version, region, prompt_tokens,
                        cached_tokens, completion_tokens, finish_reason, started_at, ended_at
usage_minutely (OLAP)   org_id, model, minute -> sums        (billing, dashboards)
ledger          (SQL)   org_id, period, line items, credits  (double-entry, see 17-payment-system)
stream_buffer   (Redis) req_id -> list of token events, TTL 10 min  (chat resume only)
prefix_index    (in-memory at cluster router) block_hash -> replicas holding it, last_seen
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Check/consume rate limit | 35k/s + refunds | `org_id#model` | Local token buckets, synced per region |
| Resolve model alias → version, replicas | 35k/s | `alias` | Registry cached in every gateway (30 s TTL) |
| Route by prefix | 35k/s | block hashes of the prompt | Router's in-memory prefix index |
| Emit usage | 35k/s | `request_id` | Log (partitioned by `org_id`) |
| Spend check for prepaid orgs | 35k/s | `org_id` | Cached counter, updated from the usage stream |
| Billing aggregation | batch | `(org_id, period)` | OLAP → ledger |

Nothing on the request path touches a disk-backed database synchronously: limits, registry and
prefix index are in memory, usage is an asynchronous append.

---

## 5. High-level design

```mermaid
flowchart LR
    Client["Clients<br/>chat app, API SDKs"] --> Edge["Edge gateway<br/>TLS, auth, SSE"]
    Edge --> Admit["Admission<br/>TPM and RPM buckets, spend"]
    Admit --> Safety["Input safety<br/>classifier"]
    Admit --> GRouter["Global router<br/>region by capacity, residency"]
    GRouter --> CRouter["Cluster router<br/>KV and prefix aware"]
    CRouter --> Q["Per-model priority queues<br/>reserved, paid, free, batch"]
    Q --> Eng["Engine replicas<br/>4 GPUs, continuous batching,<br/>paged KV"]
    Eng -->|"tokens"| OutSafe["Output safety<br/>streaming windows"]
    OutSafe --> Edge
    Eng -->|"usage events"| ULog["Usage log"]
    ULog --> Meter["Metering stream job"]
    Meter --> Ledger["Usage store and ledger"]
    Meter -->|"spend counters"| Admit
    Eng -->|"cache and load reports"| CRouter
    Reg["Model registry<br/>rollout controller"] --> CRouter
    Reg --> Eng
    Weights["Weights store<br/>plus P2P distribution"] --> Eng
    BatchSvc["Batch service"] --> Q
```

- **Edge gateway:** terminates TLS, authenticates, holds the SSE connection, detects client
  disconnects and propagates cancellation.
- **Admission:** per-org token buckets (TPM, RPM), spend limits, tier → priority class. Rejects
  early with an accurate `Retry-After` rather than queueing past the SLO.
- **Global router:** picks a region with spare capacity for this model that satisfies residency.
- **Cluster router:** picks a replica using prefix-cache locality and load (deep dive 6.2).
- **Engines:** vLLM/SGLang/TensorRT-LLM-class servers (continuous batching, paged KV, chunked
  prefill) exporting KV utilization, queue depth and cached block hashes.
- **Metering:** engines emit authoritative usage events; a stream job aggregates them exactly once.
- **Registry and rollout controller:** versions, aliases, canary percentages; drives weight loading.

**Critical path: one streamed chat request**

```mermaid
sequenceDiagram
    participant C as Client
    participant G as Edge gateway
    participant A as Admission
    participant S as Input safety
    participant R as Cluster router
    participant E as Engine replica
    participant U as Usage log
    C->>G: POST completions, stream true
    G->>A: org, model, prompt tokens plus max_tokens
    A-->>G: admitted, priority paid, bucket debited
    par
        G->>S: classify prompt
    and
        G->>R: route with prompt block hashes
        R->>E: enqueue on replica holding 1,536 cached tokens
        E->>E: prefill 512 uncached tokens, chunked
    end
    S-->>G: allowed
    E-->>G: first token, TTFT about 300 ms
    G-->>C: SSE events as tokens decode, about 25 ms each
    E-->>G: finish, usage counts
    G-->>C: final event with usage, then DONE
    E->>U: usage event keyed by request_id
    G->>A: refund unused reserved tokens
```

TTFT budget (p95 < 1 s): gateway + admission ~10 ms (in memory), routing ~2 ms, queue wait (the
variable part, held < 400 ms by admission control), prefill of uncached tokens ~25–100 ms, first
decode step ~25 ms, network. The safety check runs in parallel with prefill; if it flags, the
request is cancelled before the first token is sent.

**Streaming details that matter at scale.**

- **SSE** ([`networking`](../networking/) section 13): one direction suffices, it passes proxies,
  and `id:` + `Last-Event-ID` allow resumption. Keep-alive comments every 15 s; disable response
  buffering in every proxy. For the chat app, the gateway appends events to a per-request buffer
  (Redis stream, 10 min TTL) so a reconnecting client resumes without regeneration.
- **Cancellation:** users press stop and regenerate often. The gateway detects the closed
  connection and cancels the sequence within one engine step; otherwise abandoned generations keep
  their decode slot and KV blocks.
- **Replica dies mid-stream:** re-issue to another replica with the prompt **plus the tokens
  already streamed** as the new prompt (~100 ms of prefill) and continue with the next event ID: a
  pause, not an error. Billing dedupes by `request_id`.
- **Poison requests:** an input that crashes an engine crashes every replica it is retried on.
  Cap retries at 2 and quarantine the pattern (the DLQ idea of [`messaging`](../messaging/)
  section 13).

---

## 6. Deep dives

### 6.1 Capacity planning: from a token mix to a GPU fleet

The estimate above is the method; in practice you plan per **(model, tier, prompt-length class)**
because the curve differs:

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Plan on requests/s | Replicas = QPS ÷ measured QPS per replica | Familiar | Wrong as soon as prompt or output lengths shift | Never alone |
| Plan on GPU-seconds per token class | Prefill tokens ÷ prefill rate + output tokens ÷ decode rate at the SLO's batch size | Tracks mix changes; explains cost | Needs load-tested curves per model/hardware | **Default** |
| Separate pools per class | Short-interactive, long-context, batch pools | Isolation, tuned batch sizes | Fragmentation, lower utilization | Long context (≥ 32k) and reserved tenants |
| Disaggregated prefill/decode | Prefill GPUs and decode GPUs, KV shipped between them | Each phase at its best batch; no TPOT spikes from long prefills | KV transfer (0.72 GB per 2,200-token request), more moving parts | Very large fleets, long prompts |

**Choice:** plan on GPU-seconds per token class, measured by load tests (the ML repo's section 10
method) at the batch size that meets each tier's TPOT. Long-context (> 32k) requests get their own
pool: a 120k-token prompt needs 39 GB of KV and ~11 s of prefill on one replica (297 GFLOP per token with attention), which would wreck everyone
else's TPOT. Chunked prefill (Sarathi-Serve) caps how much prefill joins any decode step: a
per-step token budget of ~512 at $B = 128$ (128 decode + ~370 prefill tokens, section 2) uses the
idle compute without stretching TPOT, which is why the plan sits near the low end of the
14,000–22,600 range.
Disaggregate once a dedicated prefill pool would run hot; the KV transfer (0.72 GB at
400 Gbit/s ≈ 15 ms over one NIC, ~4 ms striped over the four GPUs' NICs) fits a TTFT budget.
The 70% target covers N+2 replicas per pool, a 5% rollout
wave and 1-minute bursts; forecast with growth and seasonality ([`principal`](../principal/)
`capacity.hpp`), because GPUs take months to procure.

### 6.2 Routing: KV-cache-aware and prefix-aware load balancing

A follow-up turn's prompt is the previous prompt plus two messages. If it lands on the replica
that still holds that KV (in HBM or host DRAM), only the new tokens need prefill.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Round robin / random | Uniform spray | Simple | ~0 prefix hits beyond the shared system prompt | Stateless small models |
| Least outstanding work | Pick the replica with fewest queued prefill tokens and lowest KV utilization | Best load balance, tail latency | Ignores cache locality | Fallback |
| Consistent hash on `conversation_id` with bounded load | Sticky by conversation; spill to next replica past $(1+\varepsilon)$ × average (with $\varepsilon = 0.25$, no replica gets more than 1.25 times the average load) | Locality without a global index; bounded hot spots | Coarse; new conversations with shared prefixes do not benefit | Simple, robust default |
| Prefix-aware scoring | Router keeps block hash → replicas (reported by engines); score = cached tokens × w − load penalty | Captures shared system prompts, documents, few-shot prefixes | Index staleness; herding on a popular prefix | Large fleets with long shared prefixes |

**Choice:** prefix-aware scoring with a bounded-load guard, falling back to bounded-load consistent
hashing on `conversation_id` when the index is stale ([`networking`](../networking/) section 9,
`lb.hpp` `BoundedLoadHash`). Prompts are hashed in 16-token blocks, chained (each block hash
includes its predecessor, so a block hash identifies the whole prefix); engines report hashes of
blocks they hold. The load penalty uses queued prefill tokens and KV utilization, because
"least connections" lies when requests differ 100x in size (`lb_sim.hpp` shows least-outstanding
beating round robin with one slow server).

**What it is worth.** With 2,000-token prompts, going from a 10% to a 50% prefix-hit rate cuts
uncached prefill from 1,800 to 1,000 tokens. Without overlap, GPU time per request falls from
0.60 to 0.45 GPU-s, **25% of the fleet**. With chunked prefill the effect is a threshold: a
replica has ~1,160 free prefill tokens per request (16,800 ÷ 14.5, section 2), so 1,000 uncached
tokens ride free, while 1,800 spill ~640 tokens per request onto dedicated compute (+0.11 GPU-s on
0.28) and the fleet grows ~40%, so the higher hit rate saves ~28% of it. Either way, about a
quarter of the fleet. Host-DRAM KV offload makes it practical: a replica's share of host memory
(~1 TB) holds ~3M tokens (1,400 conversations), while at peak each of ~4,000 replicas needs to
keep about 8.8 req/s × 60 s think time = ~530 conversations warm (~380 GB). With TP = 4 each GPU
holds 2 of the 8 KV heads, so each pulls its quarter of the KV over its own PCIe Gen5 x16 link
(~50 GB/s achieved, ~200 GB/s per replica): reloading 0.72 GB takes **~4 ms** (0.72 ÷ 200) vs
~90 ms to recompute.

**Herding.** A viral system prompt makes every request prefer the same replica. The bounded-load
spill handles it, and hot prefixes get replicated (the hot-key replication of
[`caching`](../caching/) `hot_keys.hpp`). Prefix caches are **per org** (the org ID seeds the
block hash): sharing cached prefixes across tenants creates a timing side channel.

### 6.3 Admission control, rate limits and fairness

GPUs are the scarcest resource you own; a queue that grows past the TTFT SLO is pure waste
(users abandon, retry, and double the load: the metastable spiral of
[`reliability`](../reliability/) section 7, `metastable.hpp`).

The layers: per-org **TPM and RPM token buckets** (debit `prompt_tokens + max_tokens`, refund the
unused part at completion, since output length is unknown at admission); **priority classes**
(reserved > paid > free > batch, separate queues per model); **deadline-aware shedding** (predict
queue wait as queued tokens ÷ cluster token rate, return 429 with `Retry-After` if predicted TTFT
exceeds the SLO); **preemption** of the lowest-priority sequence when KV runs out; **reserved
replicas** whose idle time is lent to batch; SDK retries with jittered backoff (`resilience.hpp`).
The genuine design choice is where the token buckets live, at 35k admissions/s across regions:

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Central counter (Redis + Lua) | Every admission does an atomic check-and-debit | Exact | +1–2 ms, a global dependency on the hot path, hot keys for big orgs | Single region, modest rate |
| Static split | Each region gets limit ÷ regions | No coordination | Wastes quota when traffic is uneven | Fixed regional contracts |
| Local buckets + periodic sync | Each region enforces locally and exchanges consumption every ~1 s | No cross-region call, adapts to skew | Bounded overshoot during sync intervals | **Default** |

**Choice:** local + sync, the variant measured by `reliability/rate_limiters.hpp`
`simulate_distributed`. Between syncs each region is blind to what the others admitted, so the
overshoot in one limit window is about the demand arriving in one sync interval $S$: admitted ≈
min(demand, limit + demand × $S$) per window. Against a per-second limit a 1 s sync is useless
([`reliability`](../reliability/) section 9 measures **2.93x** a 100/s limit with 300/s demand);
against the per-minute TPM and RPM limits used here, the same sync lets through at most one second
of demand on top of the minute's budget: an org demanding 3x its TPM overshoots by
3 × TPM ÷ 60 = **5% per minute** (the same arithmetic as
[`39-llm-gateway.md`](39-llm-gateway.md), "What a 1 s sync costs"). A bounded few-percent overshoot
of a per-minute limit is cheaper than a global dependency; keep the sync interval short relative to
the limit's window, and shrink local shares for orgs that are persistently over.
Prepaid spend limits work the same way, fed by the metering stream (a tiny overdraft is cheaper
than a synchronous ledger read).

### 6.4 Model rollout and canary

A model version is a 70 GB artifact whose behaviour cannot be fully tested offline, deployed to
~16,000 GPUs. Treat it as both a capacity event and a product event.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Blue/green | Full second fleet, switch traffic | Instant rollback | 2x GPUs: unaffordable | Small models only |
| Rolling by replica | Drain a wave (finish in-flight), load weights, warm up, re-admit | No extra capacity beyond the wave | Mixed versions during rollout | Engine/kernel updates |
| Staged canary by traffic % | Shadow → 1% → 5% → 25% → 100% with automated gates; sticky per conversation | Real-traffic evidence, bounded blast radius | Needs capacity for both versions, quality metrics | New model weights (default) |

**Choice:** staged canary for new weights, rolling waves for engine changes. Gates per stage:
TTFT/TPOT and errors, refusal and safety-flag rates, user signals (thumbs-down, regenerate rate),
offline evals. Routing is sticky per conversation (versions do not share KV caches). API customers
pin dated versions and deprecations take months, so **several versions coexist** and capacity is
planned per version.

**Weight distribution.** ~4,000 replicas × 70 GB = 280 TB per rollout. One node pulls 70 GB at
25 Gbit/s in 70 × 8 ÷ 25 ≈ 22 s, but no store serves the whole fleet at once: stage to regional
caches, fan out peer-to-peer, verify the registry's SHA-256 before serving.

### 6.5 Metering and billing exactly once

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Gateway estimates | Count tokens at the gateway from text | Simple | Wrong for cached tokens, cancellations, tokenizer versions | Never for billing |
| Synchronous DB increment per request | Update the org's usage row at completion | Immediately exact | 35k writes/s on hot org rows; billing outage = serving outage | Small scale |
| Usage events + stream aggregation | Engine emits event keyed by `request_id`; stream job dedupes and aggregates | Off the hot path, replayable, exactly-once effects | Seconds of delay for spend counters | **Default** |

**Choice:** the engine, the only component that knows `prompt_tokens`, `cached_prompt_tokens` and
`completion_tokens` (also for cancelled streams), emits a usage event with an idempotent producer
([`messaging`](../messaging/) section 10). The stream job dedupes by `request_id`, aggregates per
(org, model, minute) and writes idempotently; daily reconciliation against gateway logs pages on a
gap > 0.01%. The ledger is double-entry ([`17-payment-system.md`](17-payment-system.md)); the same
stream feeds admission's spend counters.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x users | GPU supply (months to procure), power per site | Multi-region placement wherever GPUs exist; model routing to small models; FP4 quantization |
| 10x context length | KV memory, TTFT | Long-context pool, KV offload tiers, disaggregated prefill, context caching |
| 100s of fine-tuned variants | One replica per variant is unaffordable | Multi-LoRA serving on a shared base, routing by adapter |

**Multi-region.** GPUs are where you could buy them, not where users are. A cross-region hop adds
50–150 ms, small next to TTFT, so the global router sends traffic to regions with spare capacity
(except residency-pinned orgs). Follow the sun: move free and batch traffic into regions in their
night. If a region fails, the others absorb its paid traffic only within their headroom; free
traffic is shed first. Rate-limit state and the registry are cached locally in each region so the
data plane keeps working when the control plane does not (static stability).

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| GPU / replica failure (ECC, driver, NVLink) | Engine health, XID errors | Re-route; resume streams with prompt + streamed tokens; drain node | A pause mid-stream |
| Collective-communication hang across TP ranks | Step-time watchdog | Kill and restart the replica; re-route in-flight | Pause or retry |
| KV memory exhaustion | KV utilization > 95%, preemption rate | Preempt low priority; admission lowers caps | Batch/free slower |
| Demand spike beyond capacity | Predicted TTFT > SLO | Shed free first, 429 with `Retry-After`, degrade free to the small model | Free users wait or get a smaller model |
| Bad model release | Canary gates | Halt and roll back the canary; aliases unchanged | ≤ canary % affected |
| Poison input crashing engines | Crash correlation by request hash | Retry cap, quarantine pattern | One request fails |
| Control plane overload (cluster API, config push) | API latency | Data plane runs on cached config; staged config rollouts | None if statically stable |
| Retry storm after recovery | Request rate ≫ baseline | Jittered SDK backoff, `Retry-After`, admission | Slower recovery, no collapse |

The last two rows are not hypothetical: OpenAI's 11 December 2024 outage was caused by a new
telemetry service whose configuration overwhelmed Kubernetes control planes in large clusters,
which broke DNS-based service discovery for the data plane (OpenAI status page postmortem).

---

## 9. Security, privacy and abuse

- **Safety filters:** input classification runs in parallel with prefill (no TTFT cost unless it
  blocks); output moderation runs on streamed windows (every sentence or ~64 tokens) with a small
  hold-back buffer: more hold-back is safer but slower. A flagged window stops the stream.
- **Abuse:** free-tier farming (phone verification, device fingerprints, per-IP limits), leaked
  API keys (secret scanning, spend anomaly detection), automated jailbreak probing (account scoring).
- **Tenant isolation:** prefix caches per org; zero-retention orgs get usage counts only, no
  prompt or output logs; tool outputs are untrusted input (prompt injection), so permissions are
  enforced outside the model.
- **Supply chain:** weights verified by hash and signature before loading; signed engine images.

---

## 10. Observability and SLOs

| SLI | SLO (paid interactive) |
|---|---|
| TTFT, prompts ≤ 4k tokens | p95 < 1 s, p99 < 2.5 s |
| TPOT | p95 < 50 ms |
| Success rate (non-429) | 99.9% |
| Goodput | ≥ 95% of requests meet both TTFT and TPOT |
| Billing reconciliation gap | < 0.01% per day |

- **Goodput is stricter than the two p95 rows.** They may miss different requests, 5% + 5%, so
  together they only guarantee that 90% meet both. To guarantee 95%, aim for about 97.5% on each.
- **Measure at the right point:** TTFT from request receipt to first byte flushed (includes
  queueing), plus SDK telemetry to catch buffering proxies; bucket by prompt length and tier.
- **Engine and GPU metrics:** batch size, KV utilization, prefix hit rate, preemptions/s, queued
  prefill tokens, step time; HBM bandwidth, MFU, ECC/XID errors. Everything per model version
  (canary dashboards compare versions side by side).
- **Burn-rate alerts** (error rate ÷ allowed error rate) on TTFT and success SLOs
  ([`observability`](../observability/) section 12), percentiles merged from sketches
  (`sketches.hpp`); cost dashboards in \$ per million tokens.

---

## 11. Cost

Assumed \$2.50 per H100-hour (blended reserved price; real prices vary widely by contract).

| Item | Arithmetic | Monthly |
|---|---|---|
| Inference fleet (plan) | 16,000 GPUs × \$2.50 × 730 h (range 14,000–22,600: \$26–41M) | ≈ \$29M |
| Of which actually busy | ~3,250–5,200 GPUs average × \$2.50 × 730 | ≈ \$6–9.5M |
| CPU, gateways, Redis, logs, networking | ~5% of GPU | ≈ \$2M |

Unit economics: 10⁹ requests/day × 30 × 400 = 1.2 × 10¹³ output tokens/month. All-in,
\$29M ÷ 12M million-tokens ≈ **\$2.4 per million output tokens** (input cost folded in), with a
range of **\$2.1–3.4** from perfect chunked-prefill overlap to none. At 100% utilization the same
work would cost \$6–9.5M, ≈ \$0.50–0.80: **utilization is a 4x lever**, bigger than any kernel
optimization.

Levers in order of size: (1) **fill the trough** with the discounted batch tier, evals, synthetic
data and preemptible training, and route free traffic follow-the-sun; (2) **batch size at the SLO
edge** (32 → 128 more than halves \$/token, section 2), with higher caps for free traffic;
(3) **prefix caching and KV-aware routing**, ~25% of GPU time (section 6.2); (4) **model
routing** of easy requests to the 8B model (roughly 10x cheaper per token); (5) **quantization
and speculative decoding**, which help most at low batch, far below the compute roof.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | REST API in front of GPU servers | TTFT/TPOT SLOs per tier, streaming, quotas | Tokens/s at an SLO as the unit; separates engine from platform; tiers as an economic design |
| Data & storage | Stores requests and responses | Usage log, idempotent metering, registry with versions | KV cache as the central resource: placement, tiering to host memory, per-tenant isolation |
| Scaling | "Autoscale GPUs" | GPU-seconds per token class, batch/TPOT curve, chunked prefill | Fleet plan per model × tier × region with procurement lead time; disaggregation when it pays |
| Failure handling | Retries | Admission with deadlines, priority preemption, resume streams on replica loss | Metastability and poison inputs; static stability of the data plane under control-plane failure |
| Cost / operability | GPUs are expensive | \$ per million tokens from the batch curve | Utilization trough as the 4x lever; batch tier pricing; capacity markets between tiers |
| Evolution | New model = redeploy | Canary with quality gates, pinned versions | Multiple versions coexist for months; rollout as a capacity event; multi-LoRA, long context, agents |

**Principal-only insights**

- **Plan in GPU-seconds per token class, not requests.** Output tokens cost ~4x input per token in
  this setup, and the mix shifts with every product change (longer histories, agents, long
  documents); a requests/s plan silently goes wrong.
- **Routing is cache placement.** Where a conversation's KV lives determines about a quarter of the
  fleet's cost; the load balancer is now a cache-aware scheduler with a bounded-load guard.
- **Utilization, not kernels, is the biggest cost lever.** A 23% average utilization means the
  pricing of batch and reserved tiers is an engineering decision: they exist to fill the trough
  and to pre-sell peak capacity.
- **Shed at the front, in tokens.** Admission must reason about tokens and predicted TTFT; a queue
  that waits past the SLO converts GPU time into abandoned requests and retries.
- **Do not build** your own inference engine or kernels early; use an open engine and invest in
  routing, admission, metering and rollout, the parts that encode your business.
- **The token mix is drifting toward prefill, and prefill is drifting toward quadratic.** Agents,
  tools and documents push prompts from 2k to 100k+ tokens, where attention doubles the FLOPs per
  token (section 2) and KV per sequence reaches 39 GB. Plan the next fleet for that mix: long-context pools,
  context caching priced as a product, and a KV hierarchy (HBM → host DRAM → SSD) because storing
  KV is far cheaper than recomputing it (Mooncake's "more storage for less computation").
- **TTFT and TPOT are one knob seen from two sides.** Every prefill admitted into a decode batch
  slows every stream in it; batch size, chunked-prefill budget and admission are a single control
  loop per pool, tuned against goodput (requests meeting both SLOs), not against throughput.

---

## 13. Common mistakes and red flags

- Sizing the fleet in requests/s, or one average output length for all tiers.
- Round-robin load balancing (no cache locality, no token-aware load).
- Queueing without deadlines (a 504 after 60 s instead of an early 429); limiting requests but
  not tokens.
- Ignoring client disconnects; switching model versions mid-conversation; blue/green on ~16k GPUs.
- Billing from gateway estimates instead of engine counts, without dedupe on retries.
- Treating the KV cache as an implementation detail instead of the binding resource.

---

## 14. Follow-up questions

1. A customer sends 120k-token prompts. What changes?
   <details><summary>Answer</summary>

   KV for one sequence is 120,000 × 0.33 MB ≈ 39 GB, a sixth of a replica's KV memory, and
   prefill is not 120,000 ÷ 22,600 ≈ 5 s: attention adds ~157 GFLOP per token at an average
   position of 60k on top of the 140 GFLOP of weights, so ~11 s per replica (more if attention
   kernels run below 40% of peak). Context parallelism (splitting the prompt across replicas)
   cuts the wall time; nothing cuts the GPU-seconds. Route to a long-context pool with chunked
   prefill (so decodes are not stalled), price long context higher, and encourage context caching
   (the document prefix is cached once and reused across questions).

   </details>

2. When does disaggregated prefill/decode pay off?
   <details><summary>Answer</summary>

   When long prefills disturb TPOT and the fleet is large enough for separate pools to stay busy.
   Prefill runs compute-bound at large token batches; decode runs memory-bound at its SLO batch.
   The cost is moving KV: 0.72 GB per 2,200-token request ≈ 15 ms at 400 Gbit/s. DistServe,
   Splitwise and Mooncake describe such designs.

   </details>

3. Where does speculative decoding help in a platform?
   <details><summary>Answer</summary>

   At low batch sizes (latency tiers, reserved deployments, long outputs), where decode is far below
   the compute roof, so verifying several drafted tokens costs about one step: typical 2–3x lower
   TPOT. If each guess is right with chance $a$, $k$ guesses give $1 + a + a^2 + \cdots + a^k$
   tokens per step on average: 2.8 for $a = 0.7$ and $k = 4$. At high batch the GPU becomes
   compute-bound and the gain shrinks; acceptance rate varies by content (code and structured output
   accept more). Enable it per pool, not globally.

   </details>

4. How do you serve 500 fine-tuned variants of the same base model?
   <details><summary>Answer</summary>

   Multi-LoRA serving: one base model per replica, small adapters loaded on demand into HBM, and
   a batch mixes requests for different adapters (S-LoRA, Punica). Route by adapter for locality
   with bounded load, as with prefixes; evict cold adapters LRU. Full fine-tunes need their own
   replicas and are priced as reserved capacity.

   </details>

5. How do you stop one tenant's burst from hurting everyone's TTFT?
   <details><summary>Answer</summary>

   TPM/RPM buckets at admission; per-tenant fair queuing inside the priority class (weighted by
   tier); reserved capacity for contracts; shuffle sharding of tenants onto replica subsets so a
   pathological workload hits few replicas ([`reliability`](../reliability/) `shuffle_sharding.hpp`).

   </details>

6. How do you decide between the 70B and the 8B model per request?
   <details><summary>Answer</summary>

   A router (classifier or small model) predicts difficulty; easy requests go to the small model
   (roughly 10x cheaper per token), hard ones to the flagship; optionally cascade (answer with
   the small model, escalate if confidence is low). Gate it with offline evals and online
   satisfaction metrics per segment; never silently downgrade paid tiers.

   </details>

7. A region loses 30% of its GPUs. What happens?
   <details><summary>Answer</summary>

   Admission sees lower token capacity and predicted TTFT rises: shed batch and free first,
   reroute non-residency-pinned paid traffic to other regions within their headroom, preempt
   batch on reserved-but-idle replicas. Reserved tenants keep their capacity. Recovery: drain and
   replace nodes; rate-limited re-admission to avoid a retry spike.

   </details>

8. How would you guarantee a strict hard spend limit?
   <details><summary>Answer</summary>

   Reserve the worst case at admission (`prompt + max_tokens` priced) against a balance held by
   a single authority for that org (a strongly consistent counter), and release the unused part
   at completion. That adds a round trip per request, so offer it only to hard-capped accounts;
   others get the eventually consistent counter with a small overdraft.

   </details>

### Variants to practice

1. **Most traffic becomes agent loops: a task makes 20 sequential model calls on a context that grows to 30k tokens, with tool calls of 2–10 s between them.**

   <details><summary>What changes</summary>

   Each step re-sends the whole context plus a small delta, so the prefix-hit rate approaches 100%
   and prefill gets cheap, but a 30k-token context holds 30,000 × 0.33 MB ≈ 9.8 GB of KV that sits
   idle for seconds during every tool call. The decision that flips is KV residency: idle contexts
   must leave HBM (220 GB per replica holds only ~22 of them) for host DRAM, where ~1 TB holds ~100
   agents instead of 1,400 conversations, and then local NVMe or a remote KV tier, with the router
   pinned to the agent session rather than chasing load (6.2). Admission flips from per request to
   per task: shedding step 15 of 20 wastes the GPU time of the first 14, so admit a task with a
   reservation and give in-flight tasks priority over new ones ([`reliability`](../reliability/)
   section 7). The SLO becomes task completion time, roughly 20 × (TTFT + decode) plus tool time, so
   TTFT per step matters more than TPOT.

   </details>

2. **A voice-assistant customer needs TPOT p99 < 20 ms and TTFT p99 < 300 ms, on dedicated capacity.**

   <details><summary>What changes</summary>

   The section 2 curve sets the price: $t_{\text{step}} = (70 + 0.72B) / 7.37$ ms, so 20 ms allows
   $B \le 107$ before any interference, and with headroom for prefill chunks joining decode steps
   you plan at $B = 64$: 15.7 ms per step, ~4,060 tokens/s per replica, about
   \$0.68 per million output tokens against \$0.48 at $B = 128$, 42% more per token. The decision
   that flips is the shared, chunked-prefill pool: one long prompt landing in a decode step breaks a
   20 ms p99, so this tier gets a dedicated pool with disaggregated prefill (the KV transfer of 6.1,
   ~15 ms, fits a 300 ms TTFT), sold as reserved units rather than per-token pay-as-you-go. Its idle
   time is lent to the batch tier only with preemption within one step, and TPOT is measured per
   stream at p99, not as a fleet average ([`estimation`](../estimation/) on queueing).

   </details>

3. **Residency spreads to 30 countries: prompts, KV caches and logs may not leave the country, and several countries have only a few hundred GPUs.**

   <details><summary>What changes</summary>

   The global router of section 7 balanced load by sending traffic wherever GPUs were free and by
   following the sun; for pinned traffic both are now illegal, so the fleet fragments into 30 pools
   that each carry their own peak, their own N+2 replicas and their own copies of every pinned model
   version. A 25-replica pool spends 8% on N+2 alone, cannot absorb a failure of its largest failure
   domain, and has no other country's trough to borrow, so the 23% average utilization of section 2
   gets worse and the \$ per million tokens rises in proportion. The decision that flips is pricing
   and placement: residency becomes a priced SKU with reserved capacity, small countries serve the
   8B model or a quantized flagship by default, and the batch tier is residency-aware so it can fill
   each pool's local trough. Prefix indexes, stream buffers and logs stay in-country; only usage
   counts, which carry no content, flow to central billing ([`security`](../security/)).

   </details>

4. **Customers can explicitly cache a 100k-token document for an hour and query it hundreds of times, paying for cache storage.**

   <details><summary>What changes</summary>

   The prefix cache of 6.2 is best effort; now it is a contract with a price per hour. One cached
   document is 100,000 × 0.33 MB ≈ 33 GB of KV, 15% of a replica's 220 GB of HBM, and re-creating it
   costs ~9 s of prefill (the attention-heavy long-context rate of section 2), so a miss is not a
   latency blip but a broken promise. The decision that flips is the KV hierarchy: cached contexts
   are pinned in host DRAM (~30 per replica, 1 TB ÷ 33 GB) or a KV store, and the router must send
   every query for that cache id to a replica that holds it. With TP = 4 the reload is striped:
   each GPU pulls its 8.25 GB quarter (2 of 8 KV heads) over its own PCIe Gen5 x16 link at
   ~50 GB/s, so 33 GB ÷ 200 GB/s ≈ **0.17 s**, about a sixth of a 1 s TTFT budget and ~50x cheaper
   than the 9 s recompute (a single-link estimate, 33 ÷ 50 = 0.66 s, would wrongly push you to pin
   everything in HBM). So host DRAM is the default home; only caches queried more than every few
   seconds earn HBM residency (15% of a replica's KV each), and a reload is a 0.17 s PCIe
   reservation the scheduler must account for so concurrent reloads don't queue behind each other.
   Capacity planning gains a storage
   dimension (GB-hours of KV per org), eviction becomes an explicit expiry, and the cache stays per
   org so cached documents never leak across tenants ([`caching`](../caching/)).

   </details>

---

## 15. Real-world references

- **Engines and scheduling:** Yu et al., *Orca: A Distributed Serving System for Transformer-Based
  Generative Models*, OSDI 2022 (iteration-level scheduling); Kwon et al., *Efficient Memory
  Management for Large Language Model Serving with PagedAttention*, SOSP 2023 (vLLM); Zheng et al.,
  *SGLang: Efficient Execution of Structured Language Model Programs* (RadixAttention prefix
  caching), 2023/NeurIPS 2024; Agrawal et al., *Taming Throughput-Latency Tradeoff in LLM Inference
  with Sarathi-Serve*, OSDI 2024 (chunked prefill).
- **Disaggregation:** Zhong et al., *DistServe*, OSDI 2024; Patel et al., *Splitwise*, ISCA 2024
  (Microsoft); Qin et al., *Mooncake: Trading More Storage for Less Computation: A KVCache-centric
  Architecture for Serving LLM Chatbot*, FAST 2025 (Moonshot AI's Kimi; arXiv version 2024).
- **Inference math:** Pope et al., *Efficiently Scaling Transformer Inference*, MLSys 2023;
  Leviathan et al., *Fast Inference from Transformers via Speculative Decoding*, ICML 2023.
- **Multi-LoRA:** Sheng et al., *S-LoRA: Serving Thousands of Concurrent LoRA Adapters*, MLSys 2024;
  Chen et al., *Punica: Multi-Tenant LoRA Serving*, MLSys 2024.
- **Platform features in production:** OpenAI API documentation on rate limits (RPM and TPM per
  usage tier), the Batch API (asynchronous, discounted, 24-hour window) and prompt caching (2024);
  Anthropic prompt caching (2024); Azure OpenAI provisioned throughput units (reserved capacity);
  NVIDIA Dynamo (2025), an open-source serving framework with KV-aware routing and disaggregated
  serving.
- **Outage:** OpenAI, *API, ChatGPT & Sora Facing Issues* postmortem, December 2024 (telemetry
  deployment overloaded Kubernetes control planes, breaking DNS-based service discovery).
- **Companion code:** the ML repo's serving module, [github.com/aman1117/ml, serving/](https://github.com/aman1117/ml/tree/main/serving):
  continuous batching, a paged KV cache with preemption, quantization and speculative decoding,
  each with checks.

Related designs: [`02-rate-limiter.md`](02-rate-limiter.md) (the TPM buckets),
[`17-payment-system.md`](17-payment-system.md) (the ledger),
[`16-metrics-monitoring.md`](16-metrics-monitoring.md) (TTFT sketches at scale).
