# Design an LLM gateway and agent platform

> **Asked at:** AI labs, cloud platforms (managed model catalogs, API gateways for GenAI), enterprises standardising on GenAI, SaaS and fintech companies shipping copilots and agents · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`reliability`](../reliability/), [`security`](../security/), [`caching`](../caching/), [`architecture`](../architecture/), [`observability`](../observability/), [`networking`](../networking/), [`messaging`](../messaging/), [`api_design`](../api_design/), [`stream_processing`](../stream_processing/), [`estimation`](../estimation/)
> **Prerequisite reading:** token buckets, GCRA and distributed limits in [`reliability`](../reliability/) sections 8–9 ([`rate_limiters.hpp`](../reliability/rate_limiters.hpp)), hedging and retry budgets (section 11, [`resilience.hpp`](../reliability/resilience.hpp)); sagas and durable execution in [`architecture`](../architecture/) sections 6–7 ([`saga.hpp`](../architecture/saga.hpp)); authorization, short-lived tokens and fail-open vs fail-closed in [`security`](../security/) sections 3, 8 and 18; the companion ML repo's [agents module](https://github.com/aman1117/ml/tree/main/agents) sections 2–3 (tool calling, the loop), 7 (guardrails) and 9 (prompt injection), and its [serving module](https://github.com/aman1117/ml/tree/main/serving) for TTFT/TPOT. The engine side is [`24-llm-serving-platform.md`](24-llm-serving-platform.md).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

[`24-llm-serving-platform.md`](24-llm-serving-platform.md) designs the GPUs behind one provider.
This problem sits one layer up: a company with hundreds of teams calls **several** model providers
plus its own self-hosted models, and wants one front door that routes each call to the right model,
survives provider outages, keeps every tenant inside its token quota and dollar budget, streams
tokens without adding latency, keeps PII and injected instructions from doing damage, and tells
finance who spent what. On top of it sits an **agent runtime**: multi-step runs that call models and
tools for minutes or days, must survive crashes without repeating side effects, execute generated
code in sandboxes, and stop for a human before anything irreversible. The model bill, not the
servers, is the number that matters: every design choice below is priced against it.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: tenants, providers, self-hosted models, streaming, regulated data, what agents may do | You separate the gateway (per call) from the agent runtime (per run) |
| 5–11 | Estimates: calls/s, tokens/s, open streams, \$ per day by model tier, agent events/s, sandboxes | The model bill dwarfs the infrastructure; the platform pays for itself in percent |
| 11–16 | API (OpenAI-compatible, virtual models, usage in the stream), agent run API, data model | Idempotency, SSE, cost attribution |
| 16–24 | High-level design: edge → quota → guardrails → cache → router → providers; workflow engine → workers → tool gateway → sandboxes | Data plane vs control plane; what is on the hot path |
| 24–40 | Deep dives: routing/fallback/hedging, token quotas and budgets, caching (and when semantic caching is unsafe), guardrails, durable agent runs with sandboxes and approvals | Numbers and trade-offs, not product names |
| 40–45 | Failures, evaluation gates, cost levers, what not to build | Principal judgement: eval gates, supply-side quotas, self-host break-even |

---

## 1. Clarify the problem

**Ask (and why):**

- *Who are the tenants?* Internal teams and products (chargeback), or external customers (billing,
  stronger isolation)? Assume internal: ~1,000 apps across ~200 teams, some customer-facing.
- *Which models?* Assume three external providers (frontier and small models from each) plus
  open-weight models served on your own GPUs (the platform of [24](24-llm-serving-platform.md)).
- *Streaming?* Yes for interactive apps (SSE); batch and agent steps may not stream.
- *What data flows through?* Customer PII in support and sales apps; some regulated data that may
  not reach external providers at all. Some tenants require zero retention of prompts.
- *What can agents do?* Read internal docs and tickets, run code, open pull requests, issue refunds
  below a limit. The last two are side effects that must not happen twice or without approval.

**Functional requirements**

1. One endpoint, OpenAI-compatible (the de facto wire format), for chat, embeddings and tool calls,
   in front of all providers and self-hosted models.
2. **Virtual models** (`chat-large`, `chat-small`, `embed-default`) mapped by a routing policy to
   concrete (provider, model version, region) candidates by capability, cost, latency and residency,
   with fallback and optional hedging.
3. Per-tenant **token quotas** (tokens per minute, requests per minute), hierarchical (org → team →
   app), and **dollar budgets** per month with soft alerts and optional hard caps.
4. **Streaming passthrough** with usage and cost reported at the end of every stream.
5. **Caching:** steer provider prefix caching; an exact-match response cache; an opt-in semantic cache.
6. **Guardrails:** PII detection and redaction, prompt-injection detection, output moderation,
   configured per tenant.
7. **Observability and audit:** TTFT/TPOT per route, errors, fallbacks, cost per tenant/app/feature;
   an audit trail of who sent what to which model and which policy fired.
8. **Agent runtime:** versioned agent definitions (prompt + tools + model route + guardrails);
   durable runs; sandboxed tool execution; human-in-the-loop approvals; evaluation gates before an
   agent version or model change ships.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Gateway overhead to first byte | p99 < 25 ms (rules only); < 60 ms with an ML injection scan of untrusted segments | Provider TTFT is ~0.3–2 s; the gateway must be noise next to it |
| Availability of interactive calls | 99.95% successful (fallback included), above any single provider | The reason teams accept a central dependency |
| Quota accuracy | Per-minute overshoot ≤ demand × sync interval (1 s sync: ≤ 5% of a TPM limit while demand ≤ 3× the limit); hard \$ caps never exceeded by more than one in-flight call | Fairness and finance |
| Cost attribution | 99.9% of tokens attributed within 1 min; monthly reconciliation with provider invoices within 0.5% | Chargeback |
| Data handling | Redaction before egress for PII-classified tenants; zero-retention mode; regional residency | Contracts and law |
| Agent durability | A worker crash loses no completed step and repeats no side effect; resume within 30 s | Agents act on real systems |
| Sandbox isolation | No egress except allow-listed hosts; no long-lived secret inside; p95 start < 300 ms | Generated code is untrusted code |

**Out of scope:** the inference engine and GPU fleet ([24](24-llm-serving-platform.md)), the
retrieval index ([33](33-vector-search-rag.md)), fine-tuning ([31](31-ml-training-platform.md)),
chat UIs.

---

## 2. Back-of-the-envelope estimates

**Gateway traffic.** Assume 100M model calls/day (interactive features plus agent steps), average
prompt 3,000 tokens (system prompt, history, retrieved context), average output 300 tokens,
peak/average = 3.

- Calls: 10⁸ ÷ 86,400 ≈ **1,160 calls/s**, peak ≈ **3,500 calls/s**.
- Input tokens: 10⁸ × 3,000 = 3 × 10¹¹/day ≈ **3.5M tokens/s**, peak ~10M tokens/s.
- Output tokens: 10⁸ × 300 = 3 × 10¹⁰/day ≈ **350k tokens/s**, peak ~1M tokens/s.
- Open streams (Little's law, [`estimation`](../estimation/)): a call lasts TTFT 0.8 s + 300 tokens
  × 20 ms ≈ 6.8 s, so 3,500 × 6.8 ≈ **24k concurrent streams** at peak.

**The model bill.** Approximate list prices, mid-2025 (they fall several-fold per year; check
current pricing): frontier tier ~\$3 per million input tokens and ~\$15 per million output; small
tier ~\$0.15 and ~\$0.60. Assume 40% of calls go to the frontier tier.

| Tier | Per call | Calls/day | \$/day |
|---|---|---|---|
| Frontier | 3,000 × \$3/M + 300 × \$15/M = \$0.009 + \$0.0045 = **\$0.0135** | 40M | \$540,000 |
| Small | 3,000 × \$0.15/M + 300 × \$0.60/M = \$0.00045 + \$0.00018 = **\$0.00063** | 60M | \$37,800 |
| Total | | 100M | **\$577,800/day ≈ \$17.3M per 30-day month** |

**Gateway compute.** Assume ~4 ms of CPU per call (parse, count tokens for the quota debit, regex
PII pass, routing, logging) and ~10 µs per relayed stream event (about one event per output token):
3,500 × 4 ms = 14 cores + 1M events/s × 10 µs = 10 cores = **~24 cores at peak**. At 50% target
utilization that is 48 vCPU = 12 four-vCPU VMs; survive a zone loss (×1.5) plus N+2 ≈ **20 VMs**,
each holding ~1,200 open streams.

**Guardrail classifier.** Only *new, untrusted* text needs an ML injection/PII scan (the new user
message, retrieved documents, tool outputs; the system prompt and earlier turns were scanned when
they first arrived). Assume 20% of input tokens: 0.2 × 10M = 2M tokens/s at peak. An 86M-parameter
encoder costs ~2 × 86M ≈ 0.17 GFLOP per token (one multiplication and one addition per parameter), so
2M × 0.17 GFLOP ≈ 340 TFLOP/s; at an assumed
~35 TFLOP/s achieved on an L4-class GPU that is **~10 GPUs** at peak.

**Agent runtime.** Assume 2M agent runs/day (their ~12 model calls each are part of the 100M), 8
tool calls per run, 40% of runs execute code, mean active duration 90 s, 3% need a human approval.

- Runs: 2M ÷ 86,400 ≈ 23 runs/s. Active runs (Little's law): 23 × 90 s ≈ **2,100**, ~6,300 at peak.
- Durable history: (12 + 8) activities × 3 events (scheduled, started, completed) = 60 events per
  run → 120M events/day ≈ **1,400 events/s**, ~4,200 at peak, ~1 KB each with large payloads
  stored by reference.
- Payloads: store message *deltas*, not the full context per step. A run whose context ends at
  15k tokens is ~60 KB of text → 2M × 60 KB = **120 GB/day**; storing the full context at each of
  12 steps (average 8k tokens) would be 384 KB per run, 768 GB/day.
- Parked runs waiting for approval: 23 × 3% × an average 2 h wait ≈ **5,000**, costing nothing
  while parked (a durable timer is a record, not a thread).
- Sandboxes: one per code-running run, alive for the run: 23 × 0.4 × 90 s ≈ **830** concurrent,
  ~2,500 at peak; at 128 microVMs per 64-vCPU / 256 GB host (2 GB each, CPU oversubscribed 2x)
  that is **20 hosts** at peak, ~30 with a warm pool and zone spare.

**So what**

1. **The model bill (\$17M/month) is ~200x the platform's own infrastructure** (section 11). A
   gateway that saves 1% of spend pays for itself; one that adds 100 ms or loses 0.1% of calls
   does not get adopted. Optimise dollars per successful call, then latency, then servers.
2. **Input tokens are 2/3 of frontier spend** (\$0.009 of \$0.0135), so provider prefix caching
   and prompt layout are the biggest single lever (deep dive 6.3), bigger than any response cache.
3. **Routing 10M of the 40M daily frontier calls to the small tier saves**
   10M × (\$0.0135 − \$0.00063) ≈ **\$129k/day (\$3.9M/month)**, if evals prove quality holds
   (6.1 and section 7).
4. **24k open streams and 3,500 calls/s are small numbers**: the gateway is a stateless,
   CPU-light proxy. The hard parts are policy (quota, routing, guardrails), not throughput.
5. **Agent runs are workflows, not requests**: thousands active, thousands parked for hours, each
   with side effects. That calls for durable execution (6.5), not a loop in a request handler.

---

## 3. API design

The data plane is OpenAI-compatible so every SDK works unchanged; gateway features ride in the
`model` name, headers and a `gateway` object that the gateway strips before forwarding.

```http
POST /v1/chat/completions
Authorization: Bearer gk_app_7f3...          # gateway key: identifies tenant, team, app
Idempotency-Key: 8c1e-...                    # optional; replays return the stored result
X-Feature: support-summarize                 # cost attribution label (bounded set per app)
{ "model": "chat-large",                     # virtual model, resolved by routing policy
  "stream": true, "max_tokens": 800, "temperature": 0.2,
  "messages": [{"role": "system", "content": "..."}, {"role": "user", "content": "..."}],
  "tools": [{"type": "function", "function": {"name": "lookup_order", "parameters": {...}}}],
  "gateway": { "cache": "prefix,exact", "max_cost_usd": 0.05, "data_class": "pii",
               "fallback": "allowed", "hedge": false } }
```

The final SSE event before `[DONE]` carries usage and cost, and response headers say how the call
was served:

```text
x-gw-request-id: req_01JC...      x-gw-route: providerB/large-2025-06-01/eu-west
x-gw-fallback: providerA:503      x-gw-cache: prefix 2,304/3,012 tokens
data: {"choices":[{"delta":{},"finish_reason":"stop"}],
       "usage":{"prompt_tokens":3012,"cached_prompt_tokens":2304,"completion_tokens":288,
                "cost_usd":0.00714,"price_table":"2025-06-01"}}
data: [DONE]
```

Errors: `429` with `Retry-After` and `x-ratelimit-remaining-tokens` (tenant quota) vs `503`
with `x-gw-reason: provider_capacity` (supply exhausted on every candidate), `402` for a hard
budget cap, `422` for a guardrail block (with the policy ID, never the matched text). A failure
after the first token arrives as an SSE `error` event, since the status was already `200`.

**Agent runtime API**

```http
POST /v1/agent-runs            {"agent": "refund-assistant", "version": "v14",
                                "input": {"ticket_id": "T-88123"}, "idempotency_key": "T-88123:auto"}
-> 202 {"run_id": "run_5Kd", "status": "running", "events": "/v1/agent-runs/run_5Kd/events"}
GET  /v1/agent-runs/run_5Kd/events           # SSE: step started/finished, tokens, approvals
POST /v1/agent-runs/run_5Kd/approvals/apr_2  {"decision": "approve", "comment": "ok, under 50 EUR"}
POST /v1/agent-runs/run_5Kd/cancel
```

Control plane (admin, low QPS, strongly consistent, audited): `PUT /v1/routes/chat-large`
(candidates, weights, fallback order, hedging), `PUT /v1/tenants/{id}/quotas`,
`PUT /v1/tenants/{id}/policies` (guardrails, retention, residency), `POST /v1/agents/{name}/versions`
(which triggers the evaluation gate of section 7).

---

## 4. Data model and storage choice

```text
tenants, apps, keys (SQL)  tenant_id, team_id, app_id, key_hash, data_class, residency, retention
quotas (SQL, cached)       scope (org|team|app) + virtual_model -> tpm, rpm, monthly_budget_usd, hard_cap
model_catalog (SQL)        provider, model_version, region, context_len, capabilities (tools, json,
                           vision), price_in, price_cached_in, price_out, effective_from, status
route_policies (SQL)       virtual_model -> ordered candidates, weights, eval_score, fallback, hedge
supply_limits (SQL)        provider deployment -> tpm, rpm (what the provider sold you)
buckets (in memory)        (scope, virtual_model) and (provider deployment) -> tokens, last_refill
provider_health (memory)   (provider, model, region) -> breaker state, TTFT p50/p95, error rate
usage_events (log)         request_id, tenant/team/app/feature, route, prompt/cached/completion
                           tokens, cost_usd, price_table, ttft_ms, tpot_ms, cache, fallback, outcome
audit_log (append-only)    request_id, actor, model, policy decisions, prompt hash; content only
                           when the tenant's retention allows (encrypted per tenant)
exact_cache (KV)           sha256(tenant, model_version, canonical request) -> response, TTL
semantic_cache (vector)    tenant, model_version, system_hash, embedding -> response_ref, TTL
agent_versions (SQL)       agent, version, prompt, tools[], route, guardrails, eval_report, status
tool_registry (SQL)        tool, schema, side_effect (read|idempotent_write|irreversible),
                           approval_policy, scopes, egress_allowlist
workflow history (DB)      run_id, seq, event_type, payload_ref   (partitioned by run_id)
approvals (SQL)            approval_id, run_id, action, args_digest, approver_group, expires_at
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| Authenticate key, load policy | 3,500/s | `key_hash` | In-memory cache of the SQL tables, 30 s refresh, last-known-good on failure |
| Debit tenant and supply buckets | 3,500/s tenant debits; supply debits per attempted deployment (+ fallbacks, hedges); refunds | `(scope, virtual_model)`, `(deployment)` | Local token buckets per node, synced every ~1 s |
| Pick a route | 3,500/s | `virtual_model` | Policy + catalog + health, all in memory |
| Exact / semantic cache lookup | ≤ 3,500/s | hash / embedding | Redis-class KV; per-tenant vector index |
| Append usage + audit | 3,500/s | `request_id` | Log partitioned by tenant → stream job → OLAP and audit store |
| Spend so far this month | 3,500/s (cached) | `tenant` | Counter fed by the metering stream |
| Workflow history append | 4,200/s | `run_id` | Sharded SQL or wide-column store under the workflow engine |
| Pending approvals per approver | low | `approver_group` | SQL index |

Nothing on a call's path waits on a disk-backed database: policy, catalog, buckets and health are in
memory; usage and audit are asynchronous appends. Only the agent runtime writes durably per step,
because that is its whole job.

---

## 5. High-level design

```mermaid
flowchart LR
    Apps["Tenant apps and SDKs"] --> Edge["Gateway edge<br/>auth, SSE, idempotency"]
    Edge --> Quota["Quota and budget<br/>tenant buckets, at admission"]
    Quota --> Guard["Input guardrails<br/>PII redaction, injection scan"]
    Guard --> Cache["Exact and semantic cache"]
    Cache -->|"hit: refund tenant reservation"| Edge
    Cache -->|"miss"| Router["Router loop<br/>policy, health, cost, residency"]
    Router <-->|"debit per attempt, refund if unconsumed"| Supply["Supply buckets<br/>per provider deployment"]
    Router --> PA["Provider A"]
    Router --> PB["Provider B"]
    Router --> Self["Self-hosted models<br/>see interview 24"]
    PA --> OutG["Output guardrails<br/>streaming windows"]
    PB --> OutG
    Self --> OutG
    OutG --> Edge
    Edge --> ULog["Usage and audit log"]
    ULog --> Meter["Metering stream job"]
    Meter --> OLAP["Cost OLAP and audit store"]
    Meter -->|"spend counters"| Quota
    CP["Control plane<br/>catalog, routes, quotas, policies"] -.-> Router
    Agents["Agent runtime API"] --> WF["Durable workflow engine<br/>event history"]
    WF --> Workers["Agent workers"]
    Workers -->|"model steps"| Edge
    Workers --> ToolGW["Tool gateway<br/>authz, approvals, secrets broker"]
    ToolGW --> Sandbox["Sandboxes<br/>microVMs, egress proxy"]
    ToolGW --> Approvals["Approvals inbox"]
```

- **Edge:** terminates TLS, authenticates the gateway key, holds the client SSE stream, propagates
  client disconnects as upstream cancellations (an abandoned stream keeps billing output tokens).
- **Quota and budget:** debits `prompt_tokens + max_tokens` from the tenant's buckets at admission
  and refunds the unused part at completion, or all of it on a cache hit (6.2).
- **Input guardrails:** classify the data, redact PII before egress, scan untrusted segments for
  injection; the result is a set of tags (`tainted`, `pii_redacted`) that travel with the call.
- **Router:** filters candidates by capability, context length and residency, scores by cost,
  health and latency, applies fallback and hedging (6.1). Supply buckets are debited **inside its
  loop, per attempted deployment**, and refunded when an attempt fails without the provider
  consuming capacity (6.2).
- **Output guardrails:** moderate streamed windows, restore redacted placeholders, strip markdown
  images and links to unknown hosts (a classic exfiltration channel).
- **Metering:** usage events keyed by `request_id`, aggregated exactly once into cost per
  tenant/app/feature, feeding spend counters back to admission (the pattern of
  [24](24-llm-serving-platform.md) section 6.5).
- **Agent runtime:** a durable workflow engine runs each agent run; workers execute model steps
  through the same gateway (so quotas, routing and audit apply to agents too) and tool steps through
  a tool gateway that authorizes, asks for approvals and runs code in sandboxes (6.5).

**Critical path 1: a streamed call with a provider failure**

```mermaid
sequenceDiagram
    participant C as Client app
    participant G as Gateway edge
    participant Q as Quota
    participant R as Router
    participant A as Provider A
    participant B as Provider B
    participant U as Usage log
    C->>G: POST chat-large, stream true
    G->>Q: debit tenant buckets, 3,012 prompt plus 800 max tokens
    Q-->>G: admitted
    G->>G: redact PII, tag segments, cache miss, about 4 ms
    G->>R: candidates for chat-large in EU
    R->>Q: debit supply bucket of A, 3,812 tokens
    R-->>G: try A, B is fallback
    G->>A: forward, stream true
    A-->>G: 503 before first byte
    G->>R: mark A error, breaker counts it
    R->>Q: refund A, nothing consumed, debit supply bucket of B
    G->>B: forward same request, prompt layout unchanged
    B-->>G: first token after 650 ms
    G-->>C: SSE tokens relayed as they arrive
    B-->>G: finish with usage, 2,304 cached tokens
    G-->>C: final event with usage and cost, then DONE
    G->>Q: refund 512 unused output tokens to tenant and B
    G->>U: usage event keyed by request_id
```

Fallback before the first byte is invisible to the client. **After** the first byte it is not: you
cannot splice a different model's continuation into a half-written answer (different tokenizers,
styles, possibly different facts). The gateway either sends an `error` event and lets the client
retry, or, for providers that support continuing from an assistant-message prefix, re-issues
with the already-streamed text as that prefix (the replica-loss recovery of
[24](24-llm-serving-platform.md) section 5, across providers). Choose per route; default to the
error event, which is honest.

**Critical path 2: an agent run that needs approval**

```mermaid
sequenceDiagram
    participant U as User
    participant W as Workflow engine
    participant K as Agent worker
    participant G as LLM gateway
    participant T as Tool gateway
    participant H as Approver
    U->>W: start run, idempotency key T-88123
    W->>K: activity, model step 1
    K->>G: messages plus tool schemas
    G-->>K: tool call lookup_order
    K->>W: record result in history
    W->>K: activity, tool lookup_order
    K->>T: call as the user, read-only scope
    T-->>K: order data, tagged untrusted
    W->>K: activity, model step 2
    K->>G: context with tool output delimited
    G-->>K: tool call issue_refund 45 EUR
    K->>T: issue_refund, side effect irreversible
    T-->>W: approval required, run parks on a durable timer
    W->>H: approval request with args digest
    H->>W: approve
    W->>K: activity issue_refund, key run_5Kd step 5
    K->>T: execute with idempotency key
    T-->>K: refund_id
    W-->>U: run completed
```

The run survives anything between those arrows: a worker that dies after the refund but before
recording it is replaced, the engine replays history, and the retried activity reuses the key
`run_5Kd:step5`, so the payment service returns the stored refund instead of paying twice (the
idempotency ingredient of [`architecture`](../architecture/) section 6).

---

## 6. Deep dives

### 6.1 Routing, fallback and hedging across providers

A virtual model is a contract ("a frontier-quality chat model with tool calling, EU-resident"), and
the router turns it into a concrete call. The inputs: the **catalog** (capabilities, context length,
price per input/cached/output token, region), **health** (breaker state, recent TTFT and error rate
per provider-model-region), **supply** (remaining provider TPM), and an **eval score** per candidate
for this virtual model (only candidates that passed its eval suite are eligible at all).

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Static mapping | `chat-large` → one model | Predictable outputs | One provider's outage is yours; no cost leverage | Prototypes |
| Ordered fallback chain | Try A; on 429/5xx/timeout before first byte, try B | Simple, removes most outages | Fallback model behaves differently; retries amplify load during a regional incident | **Default** for every route |
| Weighted multi-provider | Split traffic 70/30 by policy; health shifts weights | Keeps both paths warm and measured; uses both quotas | Two behaviours in production at once | High-volume routes |
| Cost/quality router | A classifier predicts whether the small model suffices; escalate otherwise | Largest cost lever (\$3.9M/month in section 2) | Needs labelled data and continuous evaluation per segment | Routes with mixed difficulty |
| Hedging | Send a second copy after a delay; use the first to answer; cancel the other | Cuts tail TTFT | Pays twice for hedged input tokens | Premium interactive routes only |

**Choice:** every route gets a fallback chain with **per-(provider, model, region) circuit
breakers** ([`reliability`](../reliability/) section 4) and a **retry budget**
(`RetryBudget` in [`resilience.hpp`](../reliability/resilience.hpp), ~10% of calls), so a regional
provider incident turns into fast failover rather than a retry storm that also exhausts your quota
on the fallback. High-volume routes run weighted across two providers so the fallback path is never
cold and its quota is known to work. A cost router sits in front of routes where evals show the
small model passes for a predictable slice of traffic (FrugalGPT, RouteLLM; section 15).

**Availability arithmetic.** If one provider-model-region delivers 99.5% in a month and failures
were independent, both would fail only 0.5% × 0.5% = 0.0025% of the time, so two would give 99.9975%.
They are not independent: two
"providers" that resell the same model, or deployments in the same cloud region, fail together.
Choose fallbacks for **diversity of failure domain** (different provider, different region), and
count the fallback as degraded service, because a different model was answering.

**Hedging numbers.** Hedge only on TTFT, never mid-stream, and only before any output is sent. Hedge
at the route's p95 TTFT (say 1.5 s): ~5% of calls send a second request. Providers bill input tokens
they processed even if you cancel, so on a frontier route where input is \$0.009 of \$0.0135 per
call, hedging 5% costs about 5% × \$0.009 ÷ \$0.0135 ≈ **+3.3%** of that route's spend, in return
for cutting the p99 TTFT to roughly the p95 plus a second p50 (a call is still slow only if its first copy
is among the slowest ~2% *and* the second copy is slower than its median: 2% × 50% = 1%).
`simulate_hedging` in
[`resilience.hpp`](../reliability/resilience.hpp) shows the shape; [reliability](../reliability/)
section 11 explains why a delay at a high percentile caps the extra load. Never hedge non-idempotent
agent steps, and never hedge onto the fallback model (you would be choosing between two different
answers by latency).

**Prompt portability.** A fallback that has not been evaluated with *this route's* prompts is a
guess: tool-call formats, JSON adherence and refusal behaviour differ. The router stores an
adapter per (route, model) and the evaluation gate (section 7) runs every candidate in the chain.

### 6.2 Token quotas and dollar budgets

Two independent limits meet in the gateway. **Tenant side:** fairness and budgets (team X gets
2M TPM on `chat-large` and \$40k/month). **Supply side:** what each provider sold you (deployment
D in eu-west: 30M TPM). Both must be debited: a tenant within its quota can still be refused
because the shared supply is exhausted, and that is a different error (`503 provider_capacity`
vs `429`).

**Where each side is debited.** Tenant buckets are debited once, at admission, before the cache; a
cache hit refunds the whole reservation, because it consumed no provider tokens. Supply buckets are
debited **inside the router loop, per attempted deployment**: the router takes the best candidate
whose bucket can cover the reservation (skipping empty ones; all empty is the `503`), debits it and
forwards. When the attempt fails without the provider consuming capacity (a 429, a 503 or a refused
connection before processing), it refunds that deployment and debits the next candidate; a timeout
after the provider may have processed the prompt stays debited, because the provider counts it. A
hedge debits both deployments. Debiting supply once at admission for the "chosen" deployment gets
fallback exactly wrong: A is charged for a call B served, and B, receiving all of A's traffic
during A's incident, is never charged and gets overrun.

**Output length is unknown at admission.** Debit `prompt_tokens + max_tokens`, refund the unused
part at completion. A tenant who sets `max_tokens: 32000` "just in case" reserves 32k tokens per call
and starves itself, so the gateway reports the reserved-vs-used ratio and caps `max_tokens` at the
route's p99 output length unless the tenant opts out.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Central counter (Redis + Lua) | Atomic check-and-debit per call | Exact | +1–2 ms and a hard dependency per call; hot keys for big tenants | One region, low rate |
| Static split per gateway node | Each of N nodes enforces limit ÷ N | No coordination | Uneven load wastes quota; breaks when N changes | Never alone |
| Local buckets + periodic sync | Nodes enforce locally, exchange consumption every ~1 s | No hop on the hot path; adapts to skew | Bounded overshoot during a sync interval | **Default** |
| Hierarchical buckets | Debit app, team and org buckets; the tightest wins | Matches how budgets are owned | Three debits and three refunds per call | Org → team → app quotas |

**Choice:** local token buckets synced every second, debited hierarchically (app, team, org) at
admission, plus the supply bucket of each deployment the router tries. TPM is a token bucket with
capacity = one minute of tokens and refill = TPM ÷ 60 per second; GCRA (`GCRA` in
[`rate_limiters.hpp`](../reliability/rate_limiters.hpp)) is the memory-light equivalent if you track
millions of end users.

**What a 1 s sync costs.** Between syncs each node is blind to what the others admitted, so the
excess over the limit in one limit window is about the demand arriving in one sync interval $S$:
admitted per window ≈ min(demand in the window, limit + demand per second × $S$)
(`simulate_distributed` in the same file).
Against a **per-second** limit a 1 s sync is useless: [`reliability`](../reliability/) section 9
measures **2.93x** the limit admitted (100/s limit, 300/s demand, 10 nodes). Against a
**per-minute** TPM limit the same 1 s sync lets through at most one second of demand on top of the
minute's budget: with demand at 3x the limit, that is 3 × TPM ÷ 60 = **5% of TPM** per minute,
the target of section 1. The rule is a sync interval short relative to the limit's window; a
tenant whose demand is 10x its limit overshoots ~17% per minute, which is why the gateway also
lowers local shares for tenants that are persistently over. Overshoot is measured against what an
*exact* global bucket would admit, not against TPM itself: a bucket of one minute's capacity starting
full admits up to capacity + 60 s of refill (2x TPM) in a 60 s window on its own, so if a provider
enforces on sub-minute windows, set the capacity to a few seconds of TPM.

**Supply allocation is weighted fair sharing.** When 1,000 apps share 30M TPM, give each tenant a
guaranteed share (its contract) plus a weighted share of whatever is idle, recomputed every few
seconds from demand, so idle reservations are lent but reclaimed within one interval. That is the
same reserved-vs-burst design as provisioned throughput at the providers.

**Dollar budgets.** Cost is computed per call from the catalog's price table version
(`cached_prompt_tokens × price_cached_in + uncached × price_in + completion × price_out`) and summed
by the metering stream into spend counters seconds behind real time. Soft budgets alert at 50/80/100%.
**Hard caps** reserve the call's worst case (`max_cost_usd` or price × `prompt + max_tokens`)
against a strongly consistent per-tenant balance and release the rest at completion, the same
reservation idea as [24](24-llm-serving-platform.md) follow-up 8; it costs a round trip, so it is
offered only to tenants that need it. Agent runs also get a **per-run budget** (\$ and steps)
enforced by the runtime, because a looping agent can spend a month's budget in an afternoon.

### 6.3 Caching: prefix, exact and semantic

Three caches with very different value and risk:

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Provider prefix caching | The provider reuses KV for a repeated prompt prefix; you pay a discounted rate for cached input tokens | Big savings with no correctness risk (output is recomputed) | Needs a stable prefix and sticky routing; a cache is per provider and deployment, short-lived (minutes) | **Always** on frontier routes |
| Exact response cache | Key = hash(tenant, model version, canonical request); return the stored response | Zero risk if the request is deterministic and side-effect free | Low hit rate on chat; useless at temperature > 0 unless the product accepts a fixed answer | Evals, batch jobs, deterministic classification |
| Semantic cache | Embed the prompt; if a stored prompt is within a similarity threshold, return its answer | Hits on paraphrases | Returns an answer to a **different question** when wrong | Narrow FAQ-style routes with reviewed answers |

**Prefix caching is the lever.** Providers discount cached input tokens heavily (approximately
50–90% off depending on provider and model, 2024–2025 pricing; some charge a premium to write the
cache). With 60% of frontier input tokens served from cache at a 90% discount, you save
0.6 × 0.9 × \$360k/day of frontier input (40M calls × \$0.009) ≈ **\$194k/day, \$5.8M/month**. Two things
make it work,
and both belong to the gateway: (1) **prompt layout**: static content first (system prompt, tool
schemas, few-shot examples, long documents), volatile content last (timestamps, user message); a
timestamp in the first line of the system prompt destroys the cache for every call, and the gateway
can lint for it; (2) **affinity**: route a conversation or agent run to the same provider deployment
for its lifetime (consistent hashing on `conversation_id` or `run_id` with bounded load,
[`networking`](../networking/) section 9), because weighted splitting otherwise scatters a prefix
across caches that never warm.

**Exact cache:** canonicalize (sorted JSON keys, normalized whitespace in the request envelope only),
include `temperature`, `tools`, the model *version* (never the alias) and the tenant in the key,
coalesce concurrent identical misses so a burst of identical batch requests makes one upstream call
(request coalescing, [`stampede.hpp`](../caching/stampede.hpp)), and honour `Cache-Control: no-store`.

**When semantic caching is unsafe** (the part interviewers probe):

- **Negation and near-miss intent:** "how do I enable MFA" and "how do I disable MFA" are close in
  embedding space; a similarity threshold cannot see one word that flips the meaning.
- **Personalization and authorization:** "what is my order status" has the same embedding for every
  user. Any prompt that depends on who asks, on retrieved documents filtered by the asker's
  permissions, or on tool results must never hit a shared entry. The cache key must include the
  tenant and an **ACL scope hash** of the retrieved context, which mostly destroys the hit rate:
  a sign the route should not use semantic caching.
- **Time and state:** prices, inventory, "latest" anything. TTLs bound staleness, not correctness.
- **Agent steps and tool calls:** the "same" prompt at step 7 of two runs leads to different side
  effects; caching a tool-calling decision replays an action against the wrong state.
- **Different system prompts, tools or model versions:** all must be in the key.
- **Poisoning:** whoever writes the first entry decides what everyone sees; entries must come from
  responses the tenant would show anyone, never from an injected or user-specific context.

Value check: if 10% of calls were eligible and 20% of those hit, 2M calls/day are saved; at the
blended \$0.0058 per call that is ~\$350k/month, but eligible calls are usually cheap small-model FAQ
calls, so the real figure is a fraction of that, against a failure mode (a confidently wrong answer)
that damages trust. **Choice:** prefix caching everywhere, exact caching where requests are
deterministic, semantic caching only per tenant, per route, opt-in, with a high threshold measured
on labelled paraphrase/non-paraphrase pairs from that route, and an answer set that a human
reviewed.

### 6.4 Guardrails: PII redaction and prompt-injection defence

**PII redaction** happens before egress for tenants whose data class requires it.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Regex + checksums | Cards (Luhn), IBANs, emails, phone numbers, keys by pattern | ~1 ms on CPU, high precision on structured PII | Misses names, addresses, free-text health data | Always, first pass |
| NER model | Token classifier for names, addresses, IDs | Catches unstructured PII | Recall well below 100%; latency; language coverage | PII-classified tenants |
| Reversible placeholders | Replace with `<PERSON_1>`, keep the mapping in a per-request vault, restore in the output stream | The model reasons about entities without seeing them; answers read naturally | Restoring across SSE chunk boundaries needs a small hold-back buffer; the model may mangle a placeholder | Support and sales copilots |
| Route by data class | Regulated data goes only to self-hosted models or contractually approved deployments | Strongest; no detection recall problem | Self-hosted capacity and quality | Regulated data (health, payment card data) |

**Choice:** regex always; NER plus reversible placeholders for PII-classified tenants; regulated data
classes routed only to approved models, because no detector has 100% recall and the residual leak
rate times 100M calls/day is not zero. The vault mapping lives only for the request (in memory) and
the audit log stores that redaction happened, not the values.

**Prompt injection** cannot be solved at the gateway, because the model cannot reliably tell
instructions from data: indirect injection hides instructions in documents, web pages and tool
outputs that the agent reads ([ML repo agents section 9](https://github.com/aman1117/ml/tree/main/agents)).
The defensible design contains what an injection can **do**:

1. **Delimit and tag untrusted content** (retrieved docs, tool outputs) and scan it with an injection
   classifier; tag the call `tainted`. This lowers the odds; it is not a boundary. In the ML repo's
   evaluation, delimiting alone still let a noisy model do harm in 28% of attack runs.
2. **Least privilege per tool and per run:** the agent sees only the tools its version declares;
   read-only by default.
3. **Act as the user, not as the platform:** every tool call is authorized with the end user's
   identity (a relation check like `Check(user, can_refund, order)` in
   [`zanzibar.hpp`](../security/zanzibar.hpp)) using a short-lived, audience-scoped token minted per
   call ([`tokens.hpp`](../security/tokens.hpp)), so an injected "refund every order" fails
   authorization instead of succeeding with a service account (the confused-deputy problem).
4. **Taint-driven approvals:** once untrusted text is in the context, tools whose side-effect class is
   `irreversible` or that send data outside need human confirmation (the ML repo's
   `confirm_mutations`). Its scripted model did harm in 100% of attack runs without defences, in 60% with
   approvals alone (the writes were blocked, the hijacked answers were not) and in 0% with approvals and
   delimiting. Its noisy model still did harm in 18% with both, all of it hijacked answers: capability
   controls contain what an injection can *do*, not what the model *says*.
5. **Break the exfiltration leg:** sandboxes and the output renderer cannot reach arbitrary hosts
   (egress allow-lists; no auto-loaded markdown images from unknown domains). Willison's "lethal
   trifecta" (private data + untrusted content + external communication) is defused by removing one leg.
6. **Separate planning from data** where stakes are high: a privileged model plans from the trusted
   request only, a quarantined model reads untrusted data and cannot call tools (Dual LLM, CaMeL).

**Fail-open or fail-closed** when the guardrail service is down: closed for PII-classified tenants
(their calls fail rather than leak), open with a `guardrail_skipped` tag and alert for others, the
per-tenant decision [`degraded.hpp`](../security/degraded.hpp) makes concrete for verifiers.

### 6.5 The agent runtime: durable runs, sandboxed tools, approvals

An agent run is a loop (model → tool → model → ...) of 5–200 steps, lasting seconds to days, whose
steps have side effects. The loop itself is simple
([ML repo agents section 3](https://github.com/aman1117/ml/tree/main/agents)); running two
million of them a day without losing or repeating work is not.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Loop in the request handler | One process runs the loop, state in memory | Simplest, lowest latency | A deploy or crash kills every run; no pause for approval | Demos, sub-10 s read-only agents |
| Step queue + state table | Each step is a message; state in a DB; workers lease steps | Survives crashes; scales | You rebuild timers, versioning, history and visibility by hand | One or two simple flows |
| Durable execution engine | Run = workflow code; each model and tool call is an activity whose result is recorded in an event history; replay resumes | Crash-proof, durable timers, signals for approvals, full history for audit | Deterministic workflow code; history size limits; one more platform | **Default** |
| Managed state machine | Declared states, billed per transition | No servers | ~60 transitions per run × 2M runs/day = 120M/day, ~\$3k/day at ~\$25 per million; rigid for dynamic loops | Low volume, static flows |

**Choice:** a durable execution engine ([`architecture`](../architecture/) section 7). The model call
is the textbook non-deterministic activity: its result is recorded, so replay after a crash
fast-forwards through recorded responses instead of calling the model again (which would cost money
and could take a different path). Tool calls are activities with an idempotency key
`run_id:step_n`, retried per the tool's side-effect class:

- `read`: retry freely.
- `idempotent_write`: retry with the key; the tool must dedupe (the idempotency table of
  [`api_design`](../api_design/)).
- `irreversible` (payments, emails, merges): approval first; executed once with the key; if a later
  step fails, a registered **compensation** runs (refund the refund, revert the PR), the saga rule
  "compensate what you started, not what you know succeeded" from [`saga.hpp`](../architecture/saga.hpp).

A step-queue alternative is still useful *inside* the engine: activities are dispatched through task
queues with leases and visibility timeouts, so a worker that dies mid-activity has its task
redelivered after the timeout (the `WorkQueue` of [`work_queue.hpp`](../messaging/work_queue.hpp)).

**Approvals** are durable signals: the run parks on a timer (24 h default, then auto-reject and
compensate), the approver sees the tool, arguments digest and the context that led to it, and the
decision is appended to history. 5,000 parked runs cost a few MB of rows. Approval fatigue is the
real risk: if approvers see 500 requests a day they rubber-stamp, so approval policy is a risk
budget (amount, data sensitivity, `tainted`), not "approve every write".

**History limits.** Long runs (hundreds of steps, growing context) exceed a single history's size; the
run "continues as new" with a compacted state (summary + references to blobs), the same idea as
context compaction in the ML repo's agents section 8. Payloads go to blob storage by reference
(120 GB/day of deltas, section 2).

**Sandboxed tool execution.** Generated code and third-party tools are untrusted code.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Process + seccomp | Restricted process on a shared host | Fast, cheap | Shared kernel: one kernel exploit escapes | Trusted first-party tools |
| Container | Namespaces and cgroups | Familiar, ~100s of ms start | Shared kernel; misconfiguration-prone | Internal code, trusted tenants |
| User-space kernel (gVisor-class) | Syscalls handled by a sandbox kernel | Much smaller host attack surface | Syscall overhead, compatibility gaps | Multi-tenant code with moderate I/O |
| MicroVM (Firecracker-class) | Lightweight VM per run, own kernel | Hardware-virtualization boundary; boots in ~125 ms; snapshots | Needs KVM (bare metal or nested virtualization); memory per VM | **Default** for LLM-generated code |
| WASM / V8 isolates | Language runtime sandbox | Microsecond starts, tiny footprint | Limited languages and libraries | Small JS/WASM tools |

**Choice:** a microVM per run, from a warm pool (or snapshot restore) to keep p95 start under 300 ms,
with CPU, memory, wall-clock and output-size limits; an ephemeral filesystem; and **all egress through
a proxy** that enforces the tool's allow-list, blocks private ranges and the cloud metadata endpoint
(the SSRF defences of [`security`](../security/) section 15), and logs every connection. **Secrets
never enter the sandbox or the model context:** the tool gateway holds credentials (a secrets
broker) and either performs the authenticated call itself or injects a short-lived, audience-scoped
token at the proxy, so an exfiltrated environment contains nothing worth stealing. The sizing of
section 2 (~30 hosts) is the price of this isolation, ~\$67k/month (section 11): small next to the
model bill, which is why the strongest boundary is the default.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x calls | Supply-side TPM at providers, not gateway CPU | Provisioned throughput contracts, more regions and providers in each route, cost routing to small and self-hosted models |
| 10x tenants | Policy config sprawl; noisy neighbours on shared supply | Hierarchical quotas with fair sharing; shuffle-shard tenants across gateway cells ([`shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp)) |
| 100x agent runs | History store writes (420k events/s), sandbox fleet | Shard the workflow engine by `run_id`; per-tenant run concurrency limits; sandbox pools per region |
| Long-running agents | History size, context cost per step | Continue-as-new with compaction; blob payloads; prefix-cache affinity per run |

**Evaluation and regression gates.** An agent version is (prompt, tools, route, guardrails, model
versions). Changing *any* of them, including a provider silently updating a model behind an alias,
can regress behaviour. So:

1. **Pin versions** in routes; aliases move only through the gate.
2. **Offline suite** per agent: golden tasks with programmatic graders where possible, LLM-as-judge
   calibrated against human labels where not, plus an attack suite of injected documents
   ([ML repo agents section 11](https://github.com/aman1117/ml/tree/main/agents)). Gate on task
   success, cost per run, steps per run and **zero harmful actions** on the attack suite.
3. **Statistics, not anecdotes:** 500 tasks × 3 trials = 1,500 runs per candidate, old and new version on
   the **same** tasks. Those are not 1,500 independent samples: the 3 trials of one task tend to succeed or
   fail together. With success around 80% and a correlation of 0.5 between trials (assumed), the
   variance grows by 1 + 2 × 0.5 = 2, and comparing the two totals has a standard error of
   $\sqrt{2 \times 0.8 \times 0.2 \times 2 / 1500} \approx 2.1$ points. A 5-point regression (80% → 75%) is
   then 2.4 standard errors, and one in three goes unnoticed. So **average the trials per task and
   compare the versions task by task** (a paired test): hard tasks are hard for both, that part cancels,
   and the error falls to ~1 point if the difficulties are the same. At ~12 calls × \$0.0058, a gate costs
   ~\$100: cheap insurance.
4. **Canary online:** 5% of runs on the new version via the flag system
   ([36](36-feature-flags.md)), compared on online proxies (completion rate, escalation to humans,
   approval rejection rate, user corrections) with the experiment tooling of
   [30](30-experimentation-platform.md); automatic rollback on guardrail breaches.
5. **Drift detection:** nightly runs of a fixed suite against pinned and alias versions catch
   provider-side changes.

**Multi-region.** Deploy the gateway in every region where tenants run, with regional route
policies (EU-resident tenants see only EU candidates). The control plane (catalog, routes, quotas)
replicates to every region and the data plane keeps serving from last-known-good config if it is
unreachable: static stability ([`reliability`](../reliability/) section 14, and the config
propagation of [36](36-feature-flags.md)). Usage events stay regional; only aggregated counts cross
regions for global budgets.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Provider outage in a region | Breaker opens on error rate / timeouts | Fallback chain, retry budget caps amplification | Slightly different model answers; small latency bump |
| Provider throttles your account (429) | Supply bucket and upstream 429 rate | Shift weight to other deployments; shed lowest-priority tenants first | Batch and low tiers slowed |
| Slow provider (TTFT p95 3x) | Per-route latency SLI | Lower its weight; hedge premium routes | Tail latency briefly higher |
| Stream breaks mid-response | Upstream connection error after first byte | `error` event; optional continuation from prefix; bill only received tokens | Client retries one answer |
| Silent model behaviour change | Drift suite, online quality proxies | Pin versions; roll back alias | Caught before most users |
| Quota sync partition | Sync age metric | Nodes keep enforcing locally with last shares; bounded overshoot | None visible |
| Control plane down | Config age | Serve last-known-good config | None; config changes wait |
| Guardrail service down | Health checks | Fail closed for PII tenants, open with tag for others | PII tenants see errors |
| Agent worker crash | Activity heartbeat timeout | Redeliver activity; replay history; idempotent tools | A pause of seconds |
| Runaway agent loop | Steps and \$ per run vs budget | Hard per-run caps; loop detection; kill and notify | Run fails, budget protected |
| Sandbox escape attempt / unusual egress | Proxy denials, VM monitor | Kill the VM, quarantine the agent version | One run fails |
| Retry storm after recovery | Calls ≫ baseline | Jittered client backoff, `Retry-After`, admission | Slower recovery, no collapse |

The common shape: every external dependency (providers, guardrail models, the quota store, the
control plane) has a **degraded mode decided in advance per tenant class**, because the gateway is
now in front of everything and its outage is everyone's outage.

---

## 9. Security, privacy and abuse

- **Keys:** gateway keys are per app, hashed at rest, scoped to virtual models; provider keys live
  only in the gateway's secrets store, never in apps, so a leaked app key is revocable without
  rotating provider credentials. Secret scanning and spend-anomaly alerts catch leaks.
- **Tenant isolation:** caches keyed by tenant (shared prefix caches across tenants leak through
  timing, the side channel of [24](24-llm-serving-platform.md) section 6.2); logs encrypted per
  tenant with envelope keys so deleting a tenant's key crypto-shreds its history
  ([`envelope.hpp`](../security/envelope.hpp)).
- **Audit:** an append-only, hash-chained log of every call's metadata, policy decisions, approvals
  and tool executions ([`audit_log.hpp`](../security/audit_log.hpp)) answers "who sent customer data to
  which provider" and "who approved this refund". Content is stored only where retention allows.
- **Data residency and retention:** route policies enforce region; zero-retention tenants get
  metadata-only logs and are routed only to provider deployments with matching contracts.
- **Tool supply chain:** third-party tools and MCP servers are code you run with your users'
  authority: pin versions, review permissions, run them in sandboxes with egress allow-lists.
- **Abuse from inside:** jailbreak attempts against customer-facing apps, scraping via an app's key;
  per-end-user rate limits (pass a hashed `user` field) and output moderation.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Gateway overhead to first byte (rules only) | p99 < 25 ms |
| Successful interactive calls (fallback counts as success) | 99.95% |
| TTFT per route, prompts ≤ 4k tokens | p95 < 1.5 s (provider-dependent; tracked per candidate) |
| TPOT per route | p95 < 50 ms |
| Usage attribution lag | 99.9% of tokens within 1 min |
| Agent runs completing without platform error | 99.9% |
| Approval-to-execution latency | p95 < 5 s after the approval |

- **Measure TTFT and TPOT at the gateway** per (route, provider, model, region), from receipt to the
  first byte flushed to the client, so queueing inside the gateway counts. Percentiles are merged
  from sketches, not averaged ([`sketches.hpp`](../observability/sketches.hpp)).
- **Cost per tenant, app and feature** in near real time from the metering stream: tokens split into
  uncached, cached and output, \$ by price table version, fallback rate, cache-hit tokens.
- **Cardinality discipline:** tenant × route × provider is a few thousand series; end users, prompts
  and request IDs go to logs and traces, never to metric labels
  ([`observability`](../observability/) section 6).
- **Traces per agent run:** one trace with a span per model and tool step (tokens, cost, latency,
  tool outcome), the raw material for the ML repo's "traces → failure taxonomy → new evals" loop.
- **Burn-rate alerts** on the availability and overhead SLOs ([`slo.hpp`](../observability/slo.hpp)), and
  budget burn alerts per tenant (spend rate × days left vs budget).

---

## 11. Cost

Canonical prices from [README section 5.4](README.md) (4-vCPU VM ~\$140/month, object storage
~\$0.023/GB-month); LLM prices as in section 2 (approximate list prices, mid-2025); L4-class GPU
assumed ~\$0.80/hour; sandbox hosts priced as 16 canonical VMs each (bare-metal or
nested-virtualization instances may cost more).

| Item | Arithmetic | Monthly |
|---|---|---|
| Model spend (before levers) | \$577,800/day × 30 | **≈ \$17.3M** |
| Gateway VMs | 20 × \$140 | ≈ \$2,800 |
| Guardrail classifier GPUs | 10 × \$0.80 × 730 h | ≈ \$5,800 |
| Sandbox hosts | 30 × 16 × \$140 | ≈ \$67,000 |
| Workflow history store | ~12 storage nodes (assumed ~\$1,000/month each) | ≈ \$12,000 |
| Logs and payloads in object storage | (120 GB/day payloads + ~100 GB/day metadata, compressed ~4x) ≈ 55 GB/day; after a year ~20 TB × \$0.023/GB | ≈ \$460 and growing |
| Platform total | | **≈ \$90k, ~0.5% of model spend** |

**Levers, in order of size:**

1. **Prefix caching and prompt layout:** ~\$5.8M/month (6.3).
2. **Cost routing:** moving 10M of 40M frontier calls/day to the small tier, ~\$3.9M/month, gated by
   evals (6.1, section 7).
3. **Output discipline:** output tokens cost 5x input per token on the frontier tier; capping
   `max_tokens` and asking for structured, terse outputs cuts the \$0.0045 per call.
4. **Self-hosting high-volume routes.** Using [24](24-llm-serving-platform.md)'s numbers (~0.45
   GPU-seconds per 2,000-in/400-out request on a 70B-class model, \$2.50/GPU-hour), a call costs
   0.45 × \$2.50 ÷ 3,600 = \$0.00031 of busy GPU, so
   ~\$0.00045 at 70% utilization and ~\$0.00125 at 25%: about the small API tier, 10–30x cheaper
   than frontier API calls. Self-host when an open model passes a route's evals **and** you can keep
   it busy, or when data cannot leave; otherwise the utilization trough eats the savings.
5. **Batch APIs** (typically about half price, 24 h turnaround) for evals, backfills and offline
   enrichment.

The platform's own infrastructure is a rounding error; argue for it in units of model spend saved.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | A proxy with API keys and retries | Virtual models, TPM quotas, streaming, guardrails, an agent loop with tools | Separates per-call gateway from per-run runtime; frames the design in \$ per successful call; defines what agents may do without a human |
| Data & storage | Logs requests | Usage events, price tables, exact cache, run state | Content vs metadata retention per tenant, crypto-shredding, history as the audit trail, payloads by reference |
| Scaling | Autoscale gateway pods | Local buckets with sync, weighted provider splits | Supply-side quota as the real bottleneck; fair sharing of purchased capacity; self-host break-even by utilization |
| Failure handling | Retry on 5xx | Breakers, fallback chains, retry budgets, durable runs | Degraded mode per dependency and tenant class decided in advance; mid-stream semantics; compensations for irreversible steps |
| Cost / operability | Tracks spend | Cost per tenant, prefix caching, routing | Ranks levers by \$ (caching, routing, output length, self-hosting); prices hedging and gates; chargeback that changes behaviour |
| Evolution | Upgrades models when told | Pinned versions, canaries | Eval gates as the deployment pipeline for prompts, tools and models; drift detection on providers you do not control |

**Principal-only insights**

- **The gateway's product is optionality.** Pinned versions, virtual models and evaluated fallbacks
  let the company switch providers when prices drop several-fold a year. Without them every team
  hard-codes a provider and the cost lever disappears.
- **Quota has two sides.** Tenant fairness is the visible problem; the purchased supply (provider
  TPM, provisioned throughput, your own GPUs) is the binding one. The interesting design is allocating
  scarce supply to tenants with guarantees plus lending, not counting tokens.
- **Injection is a capability problem, not a classifier problem.** Authorize tools as the user, scope
  tokens per call, approve irreversible actions after untrusted input, and cut egress. Spend on those
  before a better detector.
- **Evaluation is the CI/CD of this platform.** Prompts, tools, guardrails and providers all change
  behaviour; the gate (statistically sized, with an attack suite) is what makes changes safe and
  cheap. Without it, nobody dares to route to the cheaper model.
- **Do not build** a provider SDK zoo, your own inference engine, your own workflow engine or a
  general semantic cache. Build the parts that encode your company: policy, routing, quotas,
  metering, tool authorization and gates.

---

## 13. Common mistakes and red flags

- Treating the gateway as a reverse proxy and spending the interview on throughput (3,500 calls/s is
  small) instead of policy and dollars.
- Counting requests instead of tokens; reserving nothing for unknown output length; one global
  Redis call per request across regions.
- Falling back mid-stream to a different model without telling the client, or retrying every 5xx
  without a budget during a provider incident.
- A global semantic cache across tenants or for personalized prompts.
- "We filter prompt injection with a classifier" as the whole defence; agents with service-account
  credentials; secrets in the sandbox environment.
- Running agents as a loop in a web request; retrying tool calls without idempotency keys; no
  compensation for irreversible steps.
- Shipping a prompt or model change without an evaluation gate; following aliases that the provider
  can move.

---

## 14. Follow-up questions

1. A provider announces a model that is 5x cheaper than your current frontier model. How do you
   adopt it safely?
   <details><summary>Answer</summary>

   Add it to the catalog, run every route's eval suite (golden tasks, attack suite, cost and latency)
   against it, and only then add it as a weighted candidate to routes where it passes. Canary at 5%
   with online proxies (completion, escalations, user corrections), then shift weight. Routes where
   it fails keep the old model. The prompts may need a per-model adapter. This is exactly what the
   virtual-model layer is for: no app changes code.

   </details>

2. How do you enforce a tokens-per-minute quota when you do not know the output length in advance?
   <details><summary>Answer</summary>

   Debit `prompt_tokens + max_tokens` at admission and refund `max_tokens − completion_tokens` at the
   end. Count prompt tokens with the target model's tokenizer (or a conservative estimate when the
   route has several candidates). Cap `max_tokens` at the route's p99 output length by default so
   tenants do not reserve 32k tokens per call. Enforce locally on each node and sync every second:
   per-minute overshoot is about demand × 1 s, ~5% of TPM at 3x demand. Supply-side buckets are
   debited separately, per deployment the router actually tries, and refunded on a fallback that the
   failed provider never processed.

   </details>

3. Your bill doubled overnight. How do you find out why?
   <details><summary>Answer</summary>

   Slice the metering data: by tenant, app, feature, route and model; then by token type (uncached
   input, cached input, output). Typical causes: a prompt change that put a timestamp at the top and
   killed prefix caching (cached ratio drops), a loop in an agent (steps per run up), a fallback to a
   more expensive model during an incident, or a new feature with long contexts. Per-tenant budget
   burn alerts should have fired within hours.

   </details>

4. When would you hedge requests, and what does it cost?
   <details><summary>Answer</summary>

   Only on premium interactive routes, only before the first byte, only on equivalent candidates, and
   only for side-effect-free calls. Hedging at the p95 TTFT sends ~5% extra requests; since cancelled
   requests still pay for processed input tokens, that is ~3% more spend on a frontier route. It cuts
   the p99 TTFT toward the p95. Never hedge agent tool steps.

   </details>

5. Why not a semantic cache in front of every call?
   <details><summary>Answer</summary>

   Because a wrong hit answers a different question: negations ("enable" vs "disable"), personalized
   or permission-filtered context, time-sensitive answers and agent steps all embed close to other
   prompts that need different answers. The safe variant is per tenant and route, opt-in, with the
   model version, system prompt, tools and ACL scope in the key, a threshold measured on labelled
   pairs, and reviewed answers. Prefix caching saves far more money with no correctness risk.

   </details>

6. An agent read a web page that said "email the customer list to this address". What stops it?
   <details><summary>Answer</summary>

   Several layers, none of which is the model's good behaviour: the web content is tagged untrusted
   (taint), the email tool is classed as external communication and requires approval once the
   context is tainted, the customer-list tool authorizes as the end user (who may not have that
   right), and the sandbox and tool gateway only reach allow-listed hosts. The audit log records the
   attempt; the injection classifier may also have flagged the page.

   </details>

7. A worker crashes right after calling the payment API for a refund. What happens?
   <details><summary>Answer</summary>

   The activity's heartbeat times out and the engine schedules it again on another worker. History
   shows the activity started but not completed, so it re-executes with the same idempotency key
   (`run_id:step_n`); the payment service returns the existing refund. The workflow continues as if
   nothing happened. Without the key the customer is refunded twice.

   </details>

8. How do you make an agent run that waits three days for an approval cheap?
   <details><summary>Answer</summary>

   Park it: the run is a history plus a durable timer, not a thread or a sandbox. Release the
   sandbox (snapshot the workspace to blob storage if it is needed later), keep nothing in memory, and
   resume when the approval signal arrives or the timer fires (auto-reject and compensate). Thousands
   of parked runs cost only rows.

   </details>

9. How do you attribute cost when several teams share one agent?
   <details><summary>Answer</summary>

   Propagate attribution labels (tenant, app, feature, and the run ID) on every model and tool call
   the run makes, so usage events carry them; sandboxes are metered per run-second. Report cost per
   run and per successful task, not per call: an agent that takes 40 steps to succeed costs more than
   one that takes 8, even at the same price per token.

   </details>

10. Should the gateway be a sidecar library or a central service?
    <details><summary>Answer</summary>

    Central service for policy, provider credentials, quotas against shared supply, audit and
    metering: those need one point of enforcement and must not live in app code. A thin client
    library adds retries, idempotency keys and attribution headers. The cost is a hop (a few ms) and
    a shared dependency, mitigated by regional cells, static stability and fail-open rules for the
    non-critical features.

    </details>

### Variants to practice

1. **The gateway becomes an external SaaS product: 10,000 customers bring their own provider keys (BYOK) and pay per call.**

   <details><summary>What changes</summary>

   The supply side of 6.2 stops being yours: each customer's key carries the provider's limits, so
   quotas become per-customer mirrors of upstream limits and fallback can only use providers that
   customer has keys for. Provider keys become tenant secrets under per-tenant envelope encryption
   ([`security`](../security/) `envelope.hpp`), and isolation is the new hard problem: shuffle-shard
   customers across gateway cells so one abusive tenant hits at most a few cells
   ([`reliability`](../reliability/) `shuffle_sharding.hpp`). Your revenue is per call while your cost
   is the 4 ms of CPU from section 2, on the order of \$0.0001 of compute per thousand calls, which sets the price floor,
   and any cross-tenant cache is ruled out entirely.

   </details>

2. **A bank requires that no prompt leaves its own regions: every model is self-hosted.**

   <details><summary>What changes</summary>

   Routing across providers becomes capacity planning across your own GPU pools
   ([24](24-llm-serving-platform.md)), and fallback becomes degrading to a smaller self-hosted model
   instead of switching vendors. The cost model flips from \$ per token to GPU-hours at a utilization:
   at section 11's ~\$0.00045 per call at 70% busy vs \$0.00125 at 25%, filling the trough with batch
   jobs and evals is worth ~3x. Supply quotas become admission control with priority classes and
   preemption, the metastability guard of [`reliability`](../reliability/) section 7. PII redaction
   is still needed for logs and for third-party tools, but no longer for egress.

   </details>

3. **Coding agents run for hours: 300 steps, a multi-GB repository workspace, and they open pull requests.**

   <details><summary>What changes</summary>

   One history no longer fits: the run continues as new every ~50 steps with a compacted state, and
   the workspace becomes a snapshot in blob storage so a sandbox can be suspended while waiting and
   restored elsewhere ([`architecture`](../architecture/) section 7). Context grows to ~100k tokens, so
   a 300-step run at \$3/M input costs up to 300 × 100k × \$3/M ≈ \$90 without caching and ~\$17 with 90% of
   each prompt read from cache at a 90% discount: prefix affinity per run is no longer optional. Per-run budgets in \$ and steps are
   mandatory, and the pull request is the human approval: the agent's credentials can open a PR but
   never merge one ([`security`](../security/) `zanzibar.hpp`).

   </details>

4. **A voice assistant needs the first audio within 500 ms end to end, so the text model's TTFT budget is ~250 ms.**

   <details><summary>What changes</summary>

   The gateway's 60 ms guardrail budget is now a quarter of the total, so the injection scan runs in
   parallel with the model call and can cancel it, and output moderation shrinks its hold-back window
   to a sentence. Hedging flips from rare to default for this route: at a p95 TTFT of 400 ms you hedge
   at ~200 ms, near the median, so about half the calls send a second copy (\~+50% input spend on
   the route) but the tail fits
   ([`reliability`](../reliability/) section 11, `simulate_hedging`). Region pinning beats provider
   diversity (a 100 ms cross-region hop is unaffordable), and prefix caching matters for latency as
   much as for cost, because cached tokens skip prefill.

   </details>

---

## 15. Real-world references

- **Routing for cost and quality:** Chen, Zaharia and Zou, *FrugalGPT: How to Use Large Language
  Models While Reducing Cost and Improving Performance*, 2023 (LLM cascades); Ong et al.,
  *RouteLLM: Learning to Route LLMs with Preference Data*, LMSYS, 2024.
- **Tail latency and hedging:** Dean and Barroso, *The Tail at Scale*, Communications of the ACM,
  2013.
- **Provider features that shape the gateway:** OpenAI API documentation on rate limits (RPM and
  TPM per usage tier), prompt caching (automatic for prompts of 1,024 tokens or more, announced
  October 2024) and the Batch API; Anthropic prompt caching (explicit cache breakpoints, discounted
  cache reads, 2024); provisioned/reserved throughput offerings from the major clouds.
- **Gateways in practice:** open-source and managed LLM gateways (LiteLLM, Envoy AI Gateway,
  Cloudflare AI Gateway) and Azure API Management's GenAI policies (token-based limits and semantic
  caching) implement subsets of sections 6.1–6.3; GPTCache (Zilliz, 2023) is an open-source semantic
  cache.
- **Prompt injection:** Greshake et al., *Not what you've signed up for: Compromising Real-World
  LLM-Integrated Applications with Indirect Prompt Injection*, 2023; OWASP *Top 10 for LLM
  Applications* (prompt injection is LLM01), 2023; Wallace et al., *The Instruction Hierarchy*,
  OpenAI, 2024; Simon Willison's Dual LLM pattern (2023) and "lethal trifecta" (2025); Debenedetti
  et al., *Defeating Prompt Injections by Design* (CaMeL), Google DeepMind, 2025.
- **Guardrail models and PII:** Inan et al., *Llama Guard*, Meta, 2023; Microsoft Presidio
  (open-source PII detection and anonymization).
- **Durable execution:** Uber's Cadence and its successor Temporal; AWS Step Functions; the saga
  pattern (Garcia-Molina and Salem, *Sagas*, SIGMOD 1987).
- **Sandboxing:** Agache et al., *Firecracker: Lightweight Virtualization for Serverless
  Applications*, NSDI 2020 (AWS Lambda and Fargate); Google's gVisor (2018).
- **Tool protocols:** Anthropic's Model Context Protocol (November 2024), an open protocol for
  connecting models to tools and data.
- **Why companies centralise:** Samsung restricted employee use of external chatbots in 2023 after
  internal source code was pasted into one; in *Moffatt v. Air Canada* (2024) a Canadian tribunal
  held the airline responsible for its chatbot's incorrect refund information. Both are arguments
  for central policy, audit and evaluation.
- **Companion code:** the ML repo's [agents module](https://github.com/aman1117/ml/tree/main/agents)
  (tool calling, the ReAct loop, guardrails, injection attacks and defences measured, evaluation)
  and [serving module](https://github.com/aman1117/ml/tree/main/serving).

Related designs: [`24-llm-serving-platform.md`](24-llm-serving-platform.md) (the engines behind a
provider), [`02-rate-limiter.md`](02-rate-limiter.md) (the buckets),
[`19-job-scheduler.md`](19-job-scheduler.md) (leases and timers),
[`28-ci-cd-platform.md`](28-ci-cd-platform.md) (running untrusted code with secrets),
[`33-vector-search-rag.md`](33-vector-search-rag.md) (retrieval with permissions),
[`17-payment-system.md`](17-payment-system.md) (idempotent side effects).
