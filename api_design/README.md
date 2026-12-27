# API design: contracts that survive retries, scale and a decade of clients

An API is the one part of your system you cannot refactor: once a phone, a partner's cron job or
a customer's ERP depends on it, every observable behaviour is a promise. Here you build from
scratch what makes an API safe to call over an unreliable network and safe to change for years:
idempotency keys with atomic insert and response replay, keyset pagination with signed opaque
cursors, HMAC-signed webhooks with jittered retries, ETag/If-Match concurrency, a protobuf-style
encoder that shows why adding a field is safe and reusing a field number is not, and a GraphQL
executor with a DataLoader and a cost limit. No framework, no protobuf or GraphQL library: you
see every line, and a check proves each claim next to a deliberately broken variant.

> **Prerequisite:** [`../estimation/`](../estimation/) (QPS, latency budgets) and
> [`../networking/`](../networking/) (HTTP/1.1 vs 2 vs 3, TLS, load balancers, why a timeout
> tells you nothing about whether the server acted). Retries and rate-limiting algorithms are
> built in [`../reliability/`](../reliability/); this module is about the *contract* side.
>
> **Used by:** [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md),
> [`../interviews/17-payment-system.md`](../interviews/17-payment-system.md) (idempotency is the
> whole interview), [`../interviews/26-hotel-reservation.md`](../interviews/26-hotel-reservation.md),
> [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md),
> [`../interviews/07-notification-system.md`](../interviews/07-notification-system.md) (webhooks),
> [`../interviews/05-news-feed.md`](../interviews/05-news-feed.md) and
> [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md) (cursor pagination),
> [`../interviews/28-ci-cd-platform.md`](../interviews/28-ci-cd-platform.md) (webhooks in, long-running operations out).

<!-- maths -->
> **Maths for this module:** [Commutative, associative, idempotent](https://github.com/aman1117/math/blob/main/sets_orders/README.md#commutative-associative-idempotent) (safe retries) · [Hash functions](https://github.com/aman1117/math/blob/main/number_theory/README.md#hash-functions) (request fingerprints) · [The birthday problem](https://github.com/aman1117/math/blob/main/probability/README.md#the-birthday-problem) (random keys) · [Geometric: waiting for a success](https://github.com/aman1117/math/blob/main/distributions/README.md#geometric-waiting-for-a-success) (how many attempts) · [Adding 1 + 2 + ... + n](https://github.com/aman1117/math/blob/main/sequences_sums/README.md#adding-1--2----n) (the price of OFFSET) · [Budgets: splitting a total](https://github.com/aman1117/math/blob/main/units/README.md#budgets-splitting-a-total) (deadlines) · [Public keys](https://github.com/aman1117/math/blob/main/number_theory/README.md#public-keys) (signed webhooks). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#api_design).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `scheduler.hpp`, `scheduler.cpp` | A small deterministic scheduler: each concurrent request is a coroutine (a C++ function that can pause and continue later), each `co_await yield()` a possible context switch chosen by a seeded random generator. A seed *is* an interleaving, so races reproduce exactly. |
| `pagination.hpp`, `pagination.cpp` | `offset_page` (walks past every skipped row) vs `keyset_page` (`WHERE (key, id) > cursor`) on an ordered `Table` with a rows-read counter; the no-tiebreaker bug; `CursorCodec` (opaque tokens: base64url JSON + HMAC, bound to the query, expiring); `list_items` (AIP-158 shape, `page_size + 1` trick); `Mutator` (inserts, deletes and `moves` that change a row's sort key); `traverse`/`audit` count duplicates and skips under concurrent writes. |
| `idempotency.hpp`, `idempotency.cpp` | `IdempotencyStore::begin` (atomic: started / replay / 409 in flight / 422 mismatch / recovered; TTL), `CheckThenActStore` (the race), `PaymentServer` + `PaymentProcessor` with crash injection, a lossy `Network`, retrying clients, and `simulate_payments` vs the closed form $1/(1-p)$. |
| `webhooks.hpp`, `webhooks.cpp` | `sign_header`/`verify` (HMAC-SHA256 over `timestamp.payload`, 300 s tolerance, rotation), `leaky_equals` vs `constant_time_equals` and a working `timing_attack`, `retry_delays` (capped exponential, none/full/equal jitter), `simulate_storm`, `NaiveReceiver` vs `SafeReceiver` (dedupe + version check), `poll_cost`. |
| `etag.hpp`, `etag.cpp` | `DocumentStore` with strong ETags, `If-Match` → 412, required preconditions → 428, `If-None-Match` → 304; `simulate_edits` counts lost updates and retries per write under random interleavings. |
| `schema_evolution.hpp`, `schema_evolution.cpp` | Varints, zigzag, a protobuf-style tag-length-value codec that skips and preserves unknown fields, four versions of a `User` message (add, remove with `reserved`, and the bug: reuse a number), a positional codec for contrast, `compatibility()` for the writer × reader matrix, and a schema registry: `registry_accepts`/`register_all` with Confluent's modes (BACKWARD, FORWARD, FULL, each optionally transitive). |
| `graphql_n1.hpp`, `graphql_n1.cpp` | A tiny GraphQL-like executor: `execute_naive` (N+1), `DataLoader` + `execute_batched` (one query per level; with `per_key_limit`, `first` is applied per parent key in the query), `max_nodes` (GitHub's documented node limit: connections only, `first` in 1..100, ≤ 500,000) and `max_objects` (everything the server may load, single-object fields included); `count_nodes` vs the level-by-level `count_direct`. |
| `api_check.cpp` | 43 checks against brute force, formulas or invariants, each section with a negative control. ~1 s. |
| `idempotency_visual.cpp` | Terminal walkthrough with the real `PaymentServer`: lost response → replay, double-click → 409 → replay, key reuse → 422, crash after the charge → recovery without a second charge, and the same lost response without a key. |
| `make_figures.cpp` → `images/` | The nine figures in this README, from the simulations above (~3 s). |

Read the header (for example `pagination.hpp`): it holds the whole mechanism. The program of the same
name next to it is a short demo that prints the numbers quoted below.

### Suggested order

1. Read sections 1–2 (why the contract is the hard part; resources, methods, errors).
2. Read section 3, run `./run api_design/idempotency_visual` (Enter through six scenes),
   then read `idempotency.hpp` and run `./run api_design/idempotency`.
3. Read section 4 and run `./run api_design/pagination`. In `pagination.cpp`, change the line
   `const Writes writes{...}`: with `.head_fraction = 1.0` (every new row goes to the top) offset
   repeats 104 rows and skips none; with `.moves = 2` keyset breaks too.
4. Read sections 5–7 and run `./run api_design/webhooks`: the timing attack forges a valid
   signature in 1,024 queries.
5. Read sections 8–9 (9.1: event contracts and schema-registry modes); run
   `./run api_design/etag` and `./run api_design/schema_evolution`: read the
   hex dump and watch BACKWARD admit a schema that BACKWARD_TRANSITIVE rejects.
6. Run `./run api_design/api_check`: every claim so far, checked.
7. Read sections 10–14 (12.1: gRPC deadlines, status codes, retries and flow control) with
   `./run api_design/graphql_n1`.
8. Read the case studies and the principal lens, answer the interview questions out loud, and do
   the exercises.

Redraw the pictures with `./run api_design/make_figures`. Run everything from the repo root;
`./run` builds the program first if needed. Each program finishes in a few seconds at most, nothing
touches the network, and every program prints the same numbers each time.

---

## 1. Why API design is a system-design topic

**The network lies about outcomes.** A client whose `POST /v1/payments` times out cannot tell
whether the server never saw it, failed, or charged the card and lost the reply
([`../networking/`](../networking/)). Clients must retry to be available
([`../reliability/`](../reliability/)), so every mutating endpoint will eventually receive the
same logical request twice. With a 20% chance of losing a request or a response, a retrying
client without idempotency keys makes $1/(1-p) = 1.25$ charges per payment ($p = 0.2$) and charges
20% of customers twice or more (section 3).

**Clients outlive your code.** An app version shipped today still calls you in three years from
phones that never update. Hyrum's law (Hyrum Wright): *with a sufficient number of users of an
API, it does not matter what you promise in the contract: all observable behaviours of your
system will be depended on by somebody.* JSON field order, error strings, IDs that happened to
increase: someone parses them (sections 9 and 14).

**The API shapes the load.** A cursor page costs 20 rows at any depth; `?offset=999000` costs
999,020 (section 4). A GraphQL schema without cost limits lets one request ask for 2,010,100
objects (section 12). The API decides which of these problems you will have, which is why
interviewers ask for it first.

```mermaid
flowchart LR
    C["Client / SDK<br/>retries with backoff,<br/>same Idempotency-Key"] --> GW["API gateway<br/>auth, rate limits,<br/>quotas, request IDs"]
    GW --> SVC["Service<br/>validation, idempotency store,<br/>ETag preconditions"]
    SVC --> DB[("Database<br/>keyset index,<br/>version column")]
    SVC --> PSP["Downstream<br/>(processor, partner)<br/>key passed through"]
    SVC --> OUT["Outbox / event log"]
    OUT --> WH["Webhook sender<br/>HMAC signature,<br/>jittered retries"]
    WH --> RX["Customer receiver<br/>verify, dedupe,<br/>order by version"]
```

One rule runs through the module: **judge every contract decision by what happens on the second
attempt, the millionth row, and the third year.**

## 2. Resources, methods, status codes and errors

**The problem.** RPC-style APIs that grow one endpoint per feature (`/getUserOrdersV2`,
`/cancelOrderNow`) end up with hundreds of inconsistent verbs, each with its own pagination,
errors and retry rules; no proxy, cache or SDK can help generically.

**The mechanism: resource-oriented design.** Model the domain as a hierarchy of *nouns*
(`publishers/123/books/456`) and apply a few *standard methods* to them, as Google's API
Improvement Proposals (AIPs 131–135) codify:

| Operation | HTTP | Safe | Idempotent | Success | Notes |
|---|---|---|---|---|---|
| Get | `GET /books/456` | yes | yes | 200 | cacheable; `If-None-Match` → 304 |
| List | `GET /books?page_token=…` | yes | yes | 200 | always paginated (section 4) |
| Create | `POST /books` | no | **no** | 201 + `Location` | needs an idempotency key (section 3), or `PUT` to a client-chosen ID |
| Replace | `PUT /books/456` | no | yes | 200 | `If-Match` against lost updates (section 8) |
| Update | `PATCH /books/456` | no | not in general | 200 | JSON Merge Patch (RFC 7396) or a field mask |
| Delete | `DELETE /books/456` | no | yes | 204 | a repeat returns 404, but the *state* is the same |
| Custom | `POST /books/456:archive` | no | depends | 200 | AIP-136: a verb that doesn't fit CRUD |

*Safe* (RFC 9110) means the client requests no state change, so crawlers and prefetchers may
call it. *Idempotent* means N identical requests have the same intended effect on server
**state** as one; a second `DELETE` returning 404 is still idempotent. RFC 9110 lets clients and
intermediaries retry idempotent requests automatically and tells them not to retry
non-idempotent ones unless they know better: that is why `POST` needs section 3. Two rules that
save you later: prefer sub-resources and state fields (`PATCH /orders/9 {"status":
"cancelled"}`) over ad-hoc verbs, and let clients pick IDs when they can (`PUT
/books/{client_uuid}` is idempotent for free).

**Status codes: a small, honest set.** Clients branch on the class first, so the class must be
right; the detail belongs in the body.

| Code | Meaning | Retry? |
|---|---|---|
| 400 / 422 | invalid request / well-formed but semantically wrong (e.g. idempotency key reused with another body) | no, fix the client |
| 401 / 403 / 404 | not authenticated / not allowed / not found (also hides existence) | no |
| 409 | conflict with current state, or the same idempotency key is still in flight | after a delay |
| 412 / 428 | `If-Match` failed (someone wrote first) / precondition required | yes, after re-reading |
| 429 | rate limited | after `Retry-After` |
| 500 / 502 / 503 / 504 | server, upstream, overload, timeout | yes, **only if** idempotent or keyed |

**The error model.** RFC 9457 (Problem Details for HTTP APIs, 2023, replacing RFC 7807) defines
a JSON body with `type`, `title`, `status`, `detail`, `instance` plus extensions; Google's
AIP-193 uses `google.rpc.Status` with typed details (`ErrorInfo.reason`, field violations,
`RetryInfo`). The shape that works:

```json
{"type": "https://api.example.com/errors/idempotency-key-reused", "status": 422,
 "code": "idempotency_key_reused", "detail": "Key 'k9' was first used with a different body.",
 "request_id": "req_8f2c1a", "retryable": false}
```

A stable machine-readable `code` clients may branch on (the message text will change); a
`request_id` that support can find in the traces ([`../observability/`](../observability/)); no
stack traces, SQL or hostnames. **When not to go resource-oriented:** chatty internal calls
(gRPC, section 12), streams (WebSockets, [`../networking/`](../networking/)), and pure commands
with no lasting resource (`POST /v1/translate`): forcing them into CRUD creates fake resources
nobody can `GET`.

## 3. Idempotency keys: making "retry the POST" safe

**The problem.** `POST /v1/payments` reaches the server, the card is charged, and the response is
lost (a reset connection, a phone in a tunnel, the client's own timeout). To the client this is
indistinguishable from a request that never arrived. Not retrying loses the sale; retrying
blindly charges twice.

**How bad is blind retrying?** Let each request and each response be lost independently with
probability $p$; the client retries until it sees a response. A lost request costs nothing, because
the server never saw it. So count only the attempts that reach the server. Each of them charges the
card. Each is the last one with probability $1-p$: its response gets through. Otherwise the client
tries again. This is like rolling a die until the first six: a roll ends the game with probability
1/6, and the game takes 6 rolls on average. In general, if every try ends the game with probability
$q$, the mean number of tries is $1/q$. Here $q = 1-p$, so the mean $E$ and the probability $P$ are

```math
E[\text{charges}] = \frac{1}{1-p}, \qquad
P(\text{charged twice or more}) = P(\text{the first response is lost}) = p .
```

At $p = 0.2$: 1.25 charges per payment and 20% of customers charged at least twice.
`simulate_payments` measures **1.253** (`api_check.cpp`, 3,000 payments; worst relative error 0.5%
over $p = 0.1, 0.2, 0.3$) and **20.2%** (the figure's 2,000-payment run). The demo seed in
`idempotency.cpp` prints 1.239 and 19.8%. That is ordinary sampling noise: the charges of one
payment have standard deviation $\sqrt{p}/(1-p) = 0.56$, so an average over 2,000 payments is
typically off by $0.56/\sqrt{2000} = 0.0125$ (its standard error), and 1.239 is 0.9 of that below
1.25. Real loss rates are far lower, but at a million payments a day even 0.01% is 100 double
charges a day.

**The mechanism.** The client generates a unique key per *logical operation* (a UUIDv4: 122 random
bits, so even among a billion keys two are equal with probability about $10^{-19}$) and sends it on
every attempt, as an `Idempotency-Key` header (Stripe's name; an IETF httpapi draft standardises
it). The server keeps one record per key:

```mermaid
stateDiagram-v2
    [*] --> InFlight: first request, atomic insert
    InFlight --> Done: handler finished, response stored
    InFlight --> InFlight: duplicate arrives, answer 409
    InFlight --> Recovered: lock expired, owner presumed dead
    Recovered --> Done: handler re-run, response stored
    Done --> Done: same fingerprint, replay stored response
    Done --> Done: same key with different body, answer 422
    Done --> [*]: TTL expires, key forgotten
```

`IdempotencyStore::begin` in `idempotency.hpp` is the whole state machine:

```cpp
if (records.contains(key) && now - records.at(key).created_at >= limits.ttl) records.erase(key);
if (!records.contains(key)) {
    records[key] = {fp, KeyState::InFlight, now, now};
    return {Outcome::Started, records.at(key)};
}
Record& rec = records.at(key);
if (rec.fingerprint != fp) return {Outcome::Mismatch, rec};
if (rec.state == KeyState::Done) return {Outcome::Replay, rec};
if (now - rec.locked_at < limits.lock_timeout) return {Outcome::InFlight, rec};
rec.locked_at = now;  // the previous owner is presumed dead: take over
++rec.executions;
return {Outcome::Recovered, rec};
```

`PaymentServer::handle` maps `Started`/`Recovered` → run the handler and store its response,
`Replay` → return the stored response byte for byte, `InFlight` → **409**, `Mismatch` → **422**.
The fingerprint is a SHA-256 of method, path and body, excluding headers like `User-Agent` (a
retry from a newer SDK is still the same request).

```mermaid
sequenceDiagram
    participant C as Client
    participant A as API server
    participant S as Idempotency store
    participant P as Payment processor
    C->>A: POST /v1/payments, Idempotency-Key k1
    A->>S: INSERT k1 IN_FLIGHT if absent
    S-->>A: started
    A->>P: charge 500 with key k1
    P-->>A: ch_1
    A->>S: k1 DONE, store 201 response
    A--xC: 201 lost in the network
    Note over C: timeout, retry with backoff
    C->>A: POST /v1/payments, Idempotency-Key k1, same body
    A->>S: INSERT k1 if absent
    S-->>A: exists, DONE, fingerprint matches
    A-->>C: replay the stored 201, no second charge
```

### 3.1 Concurrent duplicates: the insert must be atomic

A double-click or an SDK retry racing a slow first attempt arrives *while the first is still
running*. If the store does "`GET key`; if absent, `PUT key`" in two steps, both handlers see
"absent" and both charge. `CheckThenActStore` is that bug (a `co_await yield()` between check and
insert). Five concurrent copies of one request:

```
atomic insert-if-absent    charges 1   distinct responses 1
check-then-act (bug)       charges 4   distinct responses 4
```

Over 150 seeded races of 2–8 copies, the atomic store made exactly one charge with identical 201s
for all 744 requests; check-then-act double-charged in **114 of 150**. Atomic means `INSERT ...
ON CONFLICT DO NOTHING` (or a unique constraint) **in the same database as the effect**, Redis
`SET NX`, or a DynamoDB conditional put. Answer the duplicate with 409 rather than blocking: the
client already knows how to retry with backoff.

### 3.2 The crash between the side effect and the record

The handler charges the card, then the process dies before saving the response. The key stays
`IN_FLIGHT`; retries get 409 until the lock expires; then `begin` returns `Recovered` and the
handler runs **again**. `simulate_payments` with 5% crashes after the charge, $p = 0.1$: **101 of
2,000** customers double-charged when the key is not passed to the processor, **0** when it is.
Three ways to close the gap:

1. **One transaction.** If the effect is a row in your database, write it and mark the key `DONE`
   in the same transaction. Brandur Leach's Postgres design splits a request into **atomic
   phases** with **recovery points** stored on the key row, so a retry resumes where it stopped.
2. **Pass the key down.** Send a derived key (`key + ":charge"`) to every external effect so the
   downstream dedupes (`ServerOptions::propagate`, on by default).
3. **Reconcile.** For downstreams without idempotency, record the intent first and on recovery
   ask the downstream "did k1 happen?" before acting (the outbox pattern,
   [`../messaging/`](../messaging/)).

![Charges per payment and double-charged customers vs network loss](images/idempotency_retries.svg)

**What to look at:** left, the red curve (no key) sits on the dotted $1/(1-p)$ line: 1.056 at
$p = 0.05$, 1.253 at 0.2, 1.647 at 0.4 (theory 1.667); green (keys) is exactly 1.000. Orange (keys,
5% crashes, key not passed downstream) is flat at about **1.05** whatever $p$ is: every run of the
handler crashes with probability 0.05 after the charge, so a payment needs $1/(1-0.05) = 1.053$
runs, and charges, on average. Those duplicates come from crashes, so a better network will never
fix them. Right, customers charged twice: red tracks $p$ (5.4%, 20.2%, 39.6%), orange stays near 5%,
green is zero.

### 3.3 Design decisions you will be asked about

| Decision | Choose | Why |
|---|---|---|
| Who generates the key | the client | only it knows two attempts are one operation; a server may also derive one from a business key (`order_id`) |
| Scope | `(account_id, key)` | tenants can't collide with or probe each other's keys |
| Same key, different body | 422 | replaying the old response would hide a client bug |
| What is stored | status, body, key headers | the retry must see the **same** response, including the created ID |
| When to store | once side effects started | a 400 for a bad amount is returned before `begin`, so a fixed retry with the same key succeeds (checked); Stripe documents that results are saved only once an endpoint starts executing, and that retries then return the same result, 500s included |
| TTL | ≥ every client's retry horizon | Stripe documents pruning keys at least 24 h old; after the TTL a retry **executes again** (checked) |
| Lock timeout | > handler p99.9 | otherwise two handlers run at once |

**Sizing.** 1,000 mutating requests/s × 86,400 s = 86.4 million live keys; at ~1 KB each, ~86 GB:
partition by key hash ([`../partitioning/`](../partitioning/)) and expire with native TTL or
partition drops, not a `DELETE` scan. **Trade-offs:** an extra write per request, storage ∝ QPS ×
TTL, clients must handle 409/422, and the guarantee is only as strong as its weakest hop.
**When not to use it:** reads; naturally idempotent writes (`PUT` to a client ID, "set status to
X"); high-volume event pipelines, where consumer-side dedupe on event IDs (the inbox pattern) is
cheaper.

## 4. Pagination: offset vs keyset, and cursors that can't lie

**The problem.** Every `List` endpoint must paginate from day one (adding pagination later breaks
clients that expect everything in one response). The question is how to name "the next page".

**Offset pagination** names a page by position: `LIMIT 20 OFFSET 40`. It allows jumping to page
37, and it has two defects that grow with scale. *Cost grows with depth:* the database must
produce and discard the skipped rows (the PostgreSQL docs say so plainly). `rows_read_at_depth`
measures one page of 20 on a 1,000,000-row table:

```
    depth     offset   keyset
    1,000      1,020       20
  100,000    100,020       20
  999,000    999,020       20
```

Paging through everything (an export, a sync client, a crawler) adds these costs up. With 10,000
rows and pages of 20, the first page reads 20 rows, the second 40, the third 60, and the last of the
500 pages 10,000. Add them in pairs, first with last, second with second last, and so on: every pair
gives 10,020 and there are 250 pairs, so $250 \times 10{,}020 = 2{,}505{,}000$ rows, **250×** a
keyset scan. In general there are $N/L$ pages ($N$ rows, $L$ per page), and half the number of pages
times "first plus last" is

```math
L + 2L + 3L + \dots + N = \frac{1}{2} \cdot \frac{N}{L} \cdot (L + N) \approx \frac{N^2}{2L}
```

when $N$ is much larger than $L$: a table twice as large costs four times as much to export.

*Positions move:* an insert before the reader's position shifts every row down by one (the next
page repeats a row, a **duplicate**); a delete shifts them up (a **skip**). On a newest-first feed
every new post is inserted at the top.

**Keyset (seek) pagination** names a page by the last key seen:
`WHERE (created_at, id) < (:t, :id) ORDER BY created_at DESC, id DESC LIMIT 20`. Pairs are compared
like words in a dictionary: by the first entry, and only if those are equal by the second. With an
index on `(created_at, id)` that is a seek (a handful of index pages, even in a huge table) plus 20
rows at any depth, and writes elsewhere can't move a boundary defined by a *value*, **provided no
row's sort key ever changes** (`created_at` and `id` never do; `updated_at`, a score or a priority
do). From `pagination.hpp`, where `upper_bound` is a binary search for the first entry greater than
its last argument:

```cpp
auto start = table.entries.begin();
if (after) {
    const Entry last_of_its_key{after->first, std::numeric_limits<i64>::max()};
    start = std::upper_bound(start, table.entries.end(), tiebreak ? *after : last_of_its_key);
}
```

`traverse` pages through a table while a `Mutator` inserts and deletes between fetches; `audit`
counts duplicates and skipped *stable* rows (present at the start, never deleted: they must
appear exactly once). 2,000 rows, page 20, 2 inserts + 2 deletes per page:

```
offset                             duplicates   48   skipped stable rows   31 / 1808
keyset                             duplicates    0   skipped stable rows    0 / 1808
keyset (no id tiebreak), ties      duplicates    0   skipped stable rows  196 / 1830
```

The third line is the most common keyset bug: ordering by `created_at` alone when several rows
share a timestamp. The cursor keeps `t`, the next page asks for `< t`, and the remaining rows
with exactly `t` vanish, **even with no concurrent writes** (the check: 6,262 skips over 60
mutation-free tables). Append the primary key to the `ORDER BY`, the index and the cursor.
Offset can even fail to terminate: with 6 new posts at the top between fetches and a page size
of 5, the offset reader fetched 1,000 pages (the cap) of a 40-page table; keyset fetched 40.

**Keyset is only as stable as its sort key.** "Newest first" sorts by an immutable
`created_at`. "Recently active first" sorts by `updated_at`, and every edit *moves* a row: a row
the reader has not reached yet that moves into the part already read is never seen (a skip); a
row already read that moves into the part still ahead is seen twice (a duplicate).
`Writes{.moves = 2}` re-keys two rows between fetches, on the same traversal as above:

```
keyset, edits move rows anywhere   duplicates   23   skipped stable rows   30 / 1807
keyset, edited rows go to the top  duplicates    0   skipped stable rows   80 / 1816
keyset, edited rows go to the end  duplicates  460   skipped stable rows    0 / 1471
```

Mutable keys bring offset-sized anomalies back (the check: 237 duplicates and 255 skips over 30
traversals; 643 skips when edits move rows to the top). Three honest options:

1. **Paginate on an immutable key** (`created_at, id`) and sort by the mutable one only within a
   page, or show "updated" badges instead of re-sorting. The default for user-facing lists.
2. **Snapshot the list**: put a snapshot version (an MVCC timestamp, an export ID) in the token
   and serve every page as of that version (Elasticsearch's point-in-time + `search_after`,
   exercise 5). Consistent, at the cost of retaining old versions until the token expires.
3. **Accept duplicates, forbid skips, dedupe by id**: a sync API ordered by `updated_at`
   *ascending* sends every edited row to the end, after the cursor, so it is delivered again
   but never lost (third line: 460 re-deliveries, 0 skips). The client upserts by `id`, last
   version wins; that is the change-feed contract (incremental-sync tokens such as the Google
   Calendar API's `syncToken`, CDC in [`../messaging/`](../messaging/)). The check runs 30 such
   traversals: every stable row delivered, none skipped. While writes keep arriving the reader
   never reaches a final page, so a sync API ends each pass with a token meaning "caught up to
   here" and the client resumes from it later.

![Rows read per page vs depth, and total rows to page through everything](images/pagination_cost.svg)

**What to look at:** on these log scales every grid line is 10 times the one before. Left, offset
reads $d + 20$ rows at depth $d$: near the top of the list the 20 decides, but soon it is too small
to matter and the curve becomes a straight diagonal (10 times deeper costs 10 times more); keyset is
flat at 20 rows. Right, walking the whole table costs $N^2/40$ rows with offset: the annotations are
the ratio to keyset (×26 at 1,000 rows, ×250 at 10,000, ×25,000 at 1,000,000). A deep export over
offset pagination works in the demo and takes the database down at the first big customer.

![Duplicates and skips while paging under concurrent writes](images/pagination_anomalies.svg)

**What to look at:** with no writes all methods are perfect. Offset anomalies then rise roughly
linearly: at 8 inserts and 8 deletes per page, **97 duplicates and 37 skips per 1,000 rows**.
Keyset on an immutable key is exactly zero at every rate (60 randomized traversals in
`api_check.cpp`, 17,091 stable rows). Skips grow more slowly than duplicates because an insert and
a delete in the same gap cancel, and half the inserts here land at the top of the feed, so the
net shift is usually positive. The purple and pink lines are keyset with $k$ rows *re-keyed* per
page as well: 65 duplicates and 50 skips per 1,000 rows at $k = 8$, the same order as offset.
Keyset's guarantee is a property of the key, not of the technique.

**The cursor is an opaque, signed token.** Don't expose `?after_created_at=…&after_id=…`:
encode the position so you can change the sort, index or store without breaking anyone.
`CursorCodec::encode`:

```cpp
const Json body = Json::object({{"k", Json::array({position.first, position.second})},
                                {"q", query_fingerprint(query)},
                                {"t", now},
                                {"v", 1}});
const std::string payload = body.canonical();
return to_base64url(payload) + "." + to_base64url(tag(payload));  // tag: 16 bytes of HMAC-SHA256
```

It is **signed** (an edited position gets 400, not someone else's rows), **bound to the query**
(`q` hashes filters and sort: a `status=open` token is rejected for `status=closed`),
**expiring** and **versioned** (so formats can evolve). Signed is not encrypted: clients *will*
decode base64 and depend on it, so encrypt if that matters. `list_items` returns the AIP-158
shape `{items, next_page_token}` and reads `page_size + 1` rows to know whether another page
exists, so it never needs `COUNT(*)`.

**Counts, sizes and page 37.** Exact filtered counts are a scan per request on most engines:
return `has_more`, an estimate, or a capped "10,000+". Default and cap `page_size` (AIP-158 lets
the server coerce large values; `list_items` uses 20 and 100). If a UI truly needs random access,
use offset with a depth cap (Elasticsearch refuses `from + size` beyond 10,000 by default for this
reason). Sync APIs use the same idea with a change cursor ("everything modified after log
position T", [`../messaging/`](../messaging/)).

**Paginating a sharded list.** When the rows live on $S$ shards
([`../partitioning/`](../partitioning/)) and the sort key is global (e.g. `(created_at, id)`),
keyset still works: send `WHERE (k, id) < cursor ORDER BY k DESC, id DESC LIMIT L` to every
shard, merge the $S$ sorted streams, return the top $L$, and the cursor is the last `(k, id)`
returned. A page reads at most $S \cdot L$ rows whatever its depth (fetch fewer per shard and
refill on demand to cut that). Offset is far worse: page $d$ needs the top $d + L$ rows *from every
shard*, $S(d + L)$ rows, because no shard knows how many of the global first $d$ it holds
(Elasticsearch's `search_after` is the keyset version of this merge). When only a per-shard
order is promised, the token can carry one cursor per shard instead. Better still, choose the
partition key so a list lives on one shard (a user's messages partitioned by `user_id`) and
there is no scatter-gather at all: that is the real design decision.

| Option | Pros | Cons | Use when |
|---|---|---|---|
| Offset/limit | trivial, random access | cost grows with depth, duplicates/skips, may never end | small admin lists with a depth cap |
| Keyset | a seek plus $L$ rows at any depth, stable under inserts and deletes if the sort key is immutable | no random access, needs a matching index and a unique, immutable sort key | feeds, chats, exports, every public List |
| Opaque signed token | evolvable, tamper-proof, query-bound | no hand-built links | the default wrapper for keyset |
| Snapshot / change token | consistent across pages, enables sync | snapshot retention, more state | exports, mobile sync, CDC |

## 5. Filtering, sorting, partial responses and batch endpoints

**Filters and sorts are indexes you maintain forever**, because keyset pagination needs an index
whose prefix matches `filters + sort + id`. Expose a small, typed set (`?status=open&order_by=
create_time desc`), reject unsupported combinations with 400 instead of running an unindexed
query, and send full-text search to a search index fed by CDC ([`../search_geo/`](../search_geo/)).

**Partial responses.** A `fields=id,title` parameter (AIP-161 field masks; JSON:API sparse
fieldsets; GraphQL selections) saves mobile bandwidth, and should also reduce what the server
*loads*. The same masks make `PATCH` precise: `update_mask=title,status` means an old client
can't null a field it doesn't know by omitting it.

**Batch endpoints** save round trips (50 items at a 100 ms RTT ≈ 5 s of sequential calls) and
enable bulk queries. Document three things: **atomicity** (all-or-nothing for related items,
independent with per-item `{index, status, error}` results for bulk imports), **limits** (e.g.
100 items, 1 MB), and **retries** (an idempotency key per batch plus stable per-item IDs, so
retrying a partially applied batch is safe). Rate-limit by items, not requests. Don't batch what
HTTP/2 multiplexing already pipelines for free.

## 6. Long-running operations: 202, an operation resource, and polling

Some work takes minutes (exports, transcodes, provisioning). Holding a request open breaks on
proxies and mobile networks, and a timeout leaves the client unsure whether it started. Return a
handle instead:

```
POST /v1/exports   Idempotency-Key: k7   ->  202 Accepted, Location: /v1/operations/op_91
GET  /v1/operations/op_91                ->  {"name": "operations/op_91", "done": true,
                                              "response": {"export_uri": "..."}}   (or "error")
```

Google's AIP-151 standardises this `Operation` resource (`name`, `done`, `metadata` for
progress, and `response` or `error`) with optional cancel and wait. **Polling arithmetic:** a job
finishing at $T$ polled every $\Delta$ costs $T/\Delta$ requests, rounded up, and is noticed
$\Delta/2$ late on average (it can finish anywhere between two polls with equal chance, so the delay
is spread evenly from 0 to $\Delta$). `poll_cost` for a job done at 95 s: every 1 s → 95 polls, 0 s
late; every 10 s → 10 polls, 5 s late; 1 s growing ×1.5 to a 60 s cap → 10 polls, 18.3 s late (the
tenth poll comes at $1 + 1.5 + 1.5^2 + \dots + 1.5^9 = 113.3$ s). Send a
suggested interval or `Retry-After` so the *server* controls polling load (100,000 exports polled
every second is 100,000 QPS of useless reads), and offer push: a webhook (section 7) for servers,
SSE or WebSockets for browsers. Keep the operation resource anyway; it is the source of truth
when a notification is lost. **When not to:** if the p99 of the work is a few seconds, a
synchronous call with a deadline is simpler.

## 7. Webhooks done right

Webhooks invert the API: *you* call the customer's server when something happens. Everything
that can go wrong with an API call now happens on infrastructure you don't control:

```mermaid
sequenceDiagram
    participant P as Provider event log
    participant D as Delivery worker
    participant R as Receiver endpoint
    participant Q as Receiver queue
    P->>D: evt_42 invoice.paid
    D->>D: sign HMAC over t.payload
    D->>R: POST /webhooks, signature header t and v1
    R->>R: timestamp within 300 s, constant-time compare
    R->>Q: enqueue, dedupe on event id
    R-->>D: 200 within a few seconds
    Note over D,R: on timeout or 5xx, retry with backoff and jitter for days
    Q->>Q: worker applies only if version is newer
```

**Authenticity.** Anyone can `POST` to the receiver's URL. The standard scheme (Stripe's
`Stripe-Signature: t=…,v1=…` is the best-known) is HMAC-SHA256 with a per-endpoint secret over
the timestamp **and the raw body** (`webhooks.hpp`):

```cpp
inline std::string signature(const std::string& secret, i64 timestamp, const std::string& payload) {
    return hex(hmac(sha256, secret, std::to_string(timestamp) + "." + payload));
}
```

Verify the bytes as received, before any JSON parsing (re-serialising reorders keys: a classic
receiver bug). Signing the timestamp and rejecting $\lvert now - t \rvert > 300$ s stops replays of
captured deliveries (the check: ±300 s accepted, ±301 s and a day later rejected). During secret
rotation the provider emits one `v1=` per active secret and the receiver accepts either. Over 300
random payloads every valid signature verified and all 900 tampered variants (flipped body byte,
timestamp moved by 1 s, wrong secret) were rejected.

**The timing attack: why `==` is a vulnerability.** String equality stops at the first
differing character, so rejection time leaks how many leading characters were right.
`timing_attack` tries all 16 hex digits per position and keeps the slowest:

```
leaky ==       forged == real: True   (1,024 oracle queries)
constant-time  forged == real: False   (1,024 oracle queries)
```

64 × 16 = **1,024 queries** to forge an HMAC-SHA256 *without the secret*, instead of trying up to
$16^{64}$ signatures (16 choices for each of 64 characters; since $16 = 2^4$, that is
$2^{4 \times 64} = 2^{256}$). Over a network the difference per character is tiny and the attacker
needs many samples per guess, but the leak is real and the fix is free: `CRYPTO_memcmp` in OpenSSL,
`crypto.timingSafeEqual` in Node.js, `subtle.ConstantTimeCompare` in Go, `MessageDigest.isEqual` in
Java; here `constant_time_equal` in `common/hash.hpp`.

![Timing leak of an early-exit compare and the attack's progress](images/timing_attack.svg)

**What to look at:** left, early-exit compare time is a straight line in the number of correct
leading characters (1 comparison for 0, 65 for all 64): an oracle. The constant-time compare takes
64 for every guess. Right, against the leaky compare the attacker gains one character per 16 queries
and finishes at 1,024; against constant time it guesses blind and is right only by luck (4 of 64
here). The same applies to API keys, reset tokens and cursor tags (`CursorCodec` compares its tags
in constant time too).

**Retries with a long horizon.** Receivers go down. Before retry $k = 0, 1, 2, \dots$ the sender
waits $\min(6\text{ h}, 60\text{ s} \cdot 2^k)$ (`retry_delays`): 1, 2, 4, …, 256 minutes (9 waits,
511 min ≈ 8.5 h in total), then every 6 h. Ten waits of 6 h bring that to 68.5 h, so **20 attempts**
fit in 3 days: the first delivery and 19 retries. Stripe documents retrying live-mode deliveries for
up to three days with exponential backoff; GitHub documents that it does *not* automatically
redeliver failed deliveries (you redeliver from the UI or API). Either is fine if it is documented:
it is part of the contract.

![Retry schedule and how late delivery is after an outage](images/retry_schedule.svg)

**What to look at:** left, the 20th attempt lands at 68.5 h; the 21st, 6 h later, is past the 3-day
line. The orange band (equal jitter: a delay drawn between $d/2$ and $d$, where $d$ is the delay
without jitter) comes earlier and spreads late attempts by hours. Right, the hidden cost of backoff:
after the receiver recovers, the next attempt can be up to one interval away. Without jitter the
lateness is a sawtooth (0 when the outage ends right at an attempt, almost a full interval just
after one); for outages beyond ~6 h the cap bounds it. The cap is a product decision: how stale may
a customer be after they fix their endpoint?

**Jitter is not optional.** 10,000 events that fail together (a midnight billing run) retry
together forever under deterministic backoff. `simulate_storm`: receiver down 30 minutes, then
serving 50 req/s (the rest get 503):

| Jitter | Attempts | Peak after recovery | Delivered in 24 h | All delivered after |
|---|---|---|---|---|
| none | 285,000 | 10,000 req/s | 350 | never (30 attempts exhausted, 1,250 delivered) |
| equal | 69,995 | 22 req/s | 10,000 | 61 min |
| full | 75,089 | 15 req/s | 10,000 | 275 min |

The first row can be checked by hand. The waves at 0, 1, 3, 7 and 15 minutes find the receiver down:
5 × 10,000 attempts. Each of the 25 waves after that delivers 50, so they shrink from 10,000 to
8,800 events, 9,400 on average: 25 × 9,400 = 235,000 attempts and 25 × 50 = 1,250 deliveries. Seven
of those waves come in the first 24 hours: 350 deliveries.

![Retry storm with and without jitter](images/webhook_storm.svg)

**What to look at:** left, red spikes: every wave is 10,000 requests in one second against a
receiver that takes 50, so each wave delivers 50 and the rest retry together again at 31, 63, 127,
255 … minutes. Jitter spreads each wave over a window as wide as the delay (half of it for equal
jitter) and the peak drops below capacity. Right, the share of events delivered so far: equal jitter
keeps a minimum backoff of $d/2$ and wastes fewer attempts during the outage; full jitter retries
some events almost immediately (still down) and pushes others far out, so its tail is longer here.
Full jitter is the better default under *contention* ([`../reliability/`](../reliability/)); equal
jitter suits a *hard outage*. Either beats none by orders of magnitude.

**At-least-once and unordered: the receiver's job.** A delivery whose 200 was lost is retried, so
webhooks are **at-least-once**; a retried v3 can arrive after v4, so they are **unordered**.
`deliver` models both (10% of attempts fail and retry after 60 s, 120 s, …; 5% are duplicated);
20 subscriptions × 10 versions:

```
NaiveReceiver  deliveries 210  emails 210 (want 200)  objects in a stale state 8
SafeReceiver   deliveries 210  emails 200 (want 200)  objects in a stale state 0
```

Last-arrival-wins sent 10 duplicate emails and left 8 of 20 subscriptions permanently older than
reality. The safe receiver **dedupes on the event ID** (a unique index written in the same
transaction as the effect: the inbox pattern, [`../messaging/`](../messaging/)) and **applies a
change only if its version is newer**; it converged on all 40 randomized streams in the check
while the naive one was wrong on 40 of 40. Also: verify, enqueue and return 2xx fast (GitHub asks
for a response within 10 seconds), and prefer **thin events** (`{"type": "invoice.paid", "id":
"in_123"}`, then `GET` the current object) when order matters.

**Provider checklist:** deliver from a durable event log, per-endpoint secrets and queues (one
dead receiver must not block the others), auto-disable after days of failures with an email, a
delivery log with a resend button, and egress through a proxy that refuses internal addresses (a
webhook URL of `http://169.254.169.254/` is an SSRF probe of your cloud metadata service).

## 8. Concurrency control: ETags, If-Match and the lost update

**The problem.** Two clients `GET` a document, each changes something, each `PUT`s it back: the
second write silently erases the first. `etag.cpp`, 8 clients × 50 read-modify-write increments:

```
blind PUT  final count 100 / 400  lost 300  412s    0  HTTP requests per successful write 2.00
If-Match   final count 400 / 400  lost   0  412s  633  HTTP requests per successful write 5.17
```

(Every attempt is two requests, a `GET` and a `PUT`. With `If-Match`, 400 attempts succeeded and 633
got a 412: 2 × 1,033 / 400 = 5.17 requests per success.)

**The mechanism (RFC 9110 conditional requests).** `GET` returns `ETag: "v7-3f2a…"`; the write
sends it back as `If-Match` and succeeds only if the resource is unchanged, else **412**, and the
client re-reads, re-applies and retries. A server that insists answers **428** (RFC 6585) to
writes without `If-Match`. `If-None-Match` on reads returns **304** with no body, which is also
how caches revalidate ([`../caching/`](../caching/)). Underneath it is one atomic statement,
`UPDATE docs SET …, version = version + 1 WHERE id = :id AND version = :expected` (0 rows → 412);
comparing in application code and then writing reintroduces the race
([`../databases/`](../databases/)). `make_etag` combines the version and a content hash, so
A → B → A gets a new ETag (no ABA). Weak ETags (`W/"…"`) are for caching, never for `If-Match`.

![Lost updates without If-Match and retries with it](images/etag_contention.svg)

**What to look at:** left, blind PUTs lose 34% of updates with 2 clients, 80% with 8 and 93% with 32
(mean of 3 seeds). The dotted line $1 - 1/n$ is what $n$ clients in lockstep lose: in every round
all $n$ read the same version, all write, and one write survives. It is a guide, not a limit: one
client that holds an old copy for a long time erases everything written since, so an unlucky
schedule can lose more. Right, the price of correctness: requests per successful update rise from
2.0 to 2.7 (2 clients), 5.3 (8) and 9.6 (32). This is the worst case (everyone hammering one
document with zero think time); with a couple of concurrent writers optimistic concurrency is nearly
free. **When not to use it:** genuinely hot objects (counters, inventory): use a server-side atomic
operation (`POST /posts/9:like`), a short lease, or a mergeable type (CRDT counters,
[`../replication/`](../replication/)).

## 9. Versioning and compatibility: changing an API you can't change

**The goal** is to make almost every change compatible, so that versions are rare events. **In
responses**, adding a field is safe *if* clients ignore unknown fields (document it, test your
SDKs for it); removing, renaming or retyping a field is breaking; a new enum value breaks clients
that `switch` exhaustively (document enums as open). **In requests**, a new optional field whose
default preserves old behaviour is safe; a new required field, tighter validation or a changed
default is breaking. AIP-180 lists these rules: old clients must keep the same *behaviour*, not
just parseable bytes.

**Why the wire format matters: numbers, not names or positions.** `schema_evolution.hpp` encodes
each field as `varint(number << 3 | wire_type)` plus a varint, 8 bytes, or a length and bytes. A
reader skips unknown numbers (the wire type says how long they are) and gives absent fields their
defaults. `User` v2 is **47 bytes** vs 107 bytes of compact JSON:

```
08 2a | 12 03 41 64 61 | 1a 0f 61 64 61 40 ... 6d | 22 06 41 64 61 20 4c 2e | 28 05 | 32 05 61 64 6d 69 6e | 32 04 ...
id=42 | name="Ada"     | email="ada@example.com"   | display_name="Ada L."    | karma | tags="admin"           | tags=...
```

How to read it (two hex digits are one byte):

- **The key** is $8 \times \text{number} + \text{wire type}$ (`number << 3` shifts by three bits, which
  multiplies by 8). `08` is field 1 with type 0, a varint. `12` is 18 = 8 × 2 + 2: field 2 with type 2, a
  length and then that many bytes.
- **A varint** carries 7 bits of the number per byte, the lowest group first, and adds 128 to a byte
  when more bytes follow. 300 = 2 × 128 + 44, so it is sent as 44 + 128 = 172 = `ac`, then 2 = `02`.
- **Signed numbers are folded first** ("zigzag"), so that small ones stay short: 0, −1, 1, −2, 2 become
  0, 1, 2, 3, 4, that is $2n$ for $n \ge 0$ and $-2n - 1$ for $n < 0$. The karma of −3 becomes 5: the
  `05` in `28 05`.

The check decodes random messages for all nine v1/v2/v3 writer × reader pairs: new reader/old writer
gets defaults, old reader/new writer skips the unknown fields.

![Writer x reader compatibility for tag-length-value vs positional encoding](images/schema_compat.svg)

**What to look at:** left, tag-length-value is green except where a version **reused field
number 3**: v3′ deleted `email` (#3) and gave #3 to `phone`, so every old email decodes as a
phone number, with no error (pink, the worst outcome: `phone = 'bob@example.com'`). The fix is
`reserved 3;`, and `Schema` refuses to build a version that reuses a reserved number. Right, a
positional format (CSV, packed struct): appending a column makes old data unreadable for new
readers (orange, a loud error) and removing one silently shifts every later column. That is why
protobuf, Thrift and Avro carry field identity (numbers, or the writer's schema in Avro).

Two more lessons from the demo. **Preserve unknown fields** in pass-through services: a v1
service that edits `name` and re-encodes a v2 message keeps `display_name`, `karma` and `tags`
only if it carries the unknown bytes along (otherwise they come back `''`, `0`, `[]`).
**Names are free on the wire, numbers are forever**: renaming a protobuf field is
wire-compatible but breaks JSON transcoding and code; changing a number is a delete plus an add.

| Strategy | How | Pros | Cons | Use when |
|---|---|---|---|---|
| URL major version | `/v1/…`, `/v2/…` | obvious, routable | big-bang migrations; v1 lives for years | rare, large breaks (Google's AIP-185) |
| Date-based, per account | `Stripe-Version: YYYY-MM-DD`, pinned at first use | many small breaks, opt-in upgrades | a chain of version transforms to maintain | public APIs with many integrators (15.4) |
| Media-type header | `Accept: application/vnd.x.v2+json` | clean URLs | invisible in logs, easy to forget | rarely worth it |
| Only compatible change | additive + expand/contract | no version matrix | discipline, contract tests | internal gRPC APIs |

**Expand/contract** (parallel change) is the recipe when you control both sides: add the new
field and write both, move readers to the new one, stop writing the old, and remove it once
telemetry shows zero use. Each step deploys and rolls back independently, like an online schema
migration ([`../architecture/`](../architecture/)).

### 9.1 Event contracts: CloudEvents, AsyncAPI and schema-registry compatibility

**The problem.** An event (a webhook you send, a message on a Kafka topic) is an API with no
request to reject: producers and consumers deploy independently, and a consumer may read an event
written months ago (a replay from the start of a topic, a backfill). So an event contract must
pin down three things a request/response API gets for free: the **envelope** (how to route,
deduplicate and identify the payload), the **channel catalogue** (who publishes what where), and
**compatibility across every version still retained**, not just the previous one.

- **Envelope: CloudEvents** (CNCF; 1.0 in 2019). Four required attributes: `specversion`, `id`,
  `source` and `type` (e.g. `com.example.invoice.paid`); optional `time`, `subject`,
  `datacontenttype`, `dataschema`. `source` + `id` is unique per event, which makes it the
  consumer's **dedupe key** under at-least-once delivery (section 3's idea, applied to events;
  section 7's receivers do the same with a delivery ID). Protocol bindings map it onto HTTP
  headers (`ce-id`, `ce-type`, ...) or a JSON body, and onto Kafka record headers, so routers can
  filter on `type` without parsing the payload.
- **Catalogue: AsyncAPI** (3.0 in 2023) is OpenAPI for event-driven APIs: channels (topics,
  queues), messages and their schemas, `send`/`receive` operations, and protocol bindings (Kafka,
  AMQP, MQTT, WebSockets). It generates docs and contract tests the way OpenAPI does; treat it as
  the place a team publishes "this topic is a public API, here is its owner and its schema".
- **Compatibility: a schema registry** checks every new schema version before a producer may use
  it. The modes (Confluent Schema Registry's names; its default is BACKWARD):

| Mode | The new schema must... | Deploy order | Use when |
|---|---|---|---|
| BACKWARD | read data written with the latest version | consumers first | the default; consumers read only recent data |
| FORWARD | be readable by the latest version's readers | producers first | many consumers you can't upgrade quickly |
| FULL | both, against the latest version | either | producers and consumers deploy independently |
| BACKWARD/FORWARD/FULL\_TRANSITIVE | the same, against **every** registered version | as above | topics with long retention, replays, event sourcing |
| NONE | nothing | coordinated | development only |

`registry_accepts` in `schema_evolution.hpp` implements these rules on top of the section's
`compatibility()` (it tests with random messages; a real registry compares the schemas' rules,
e.g. "a field number may not change type"). The trap it demonstrates: drop `email` without
`reserved 3;` (v1b: compatible with v1), then add `phone` as field 3 (v1c: compatible with v1b,
which has no field 3). BACKWARD compares only with the latest version and registers all three;
a consumer on v1c that replays the topic from the start then reads every old email as a phone
number (`corrupt`, no error).
BACKWARD\_TRANSITIVE compares with v1 too and rejects v1c. The check asserts both, and that any
history a FULL\_TRANSITIVE registry accepts (8 random registration orders of six schemas) is
pairwise compatible in both directions when re-tested with fresh messages.

**Ordering and delivery are part of the contract too.** Say which key orders events (per
`subject` or per partition key, never globally), that delivery is at-least-once (consumers dedupe
on `source` + `id`), and how long a topic retains events (that is the window your compatibility
must cover). How partitions, consumer groups and replay work is built in
[`../messaging/`](../messaging/).

## 10. Rate limits and quotas as part of the contract

The algorithms (token bucket, GCRA, sliding windows) and distributed enforcement live in
[`../reliability/`](../reliability/). The API's job is to make limits **visible and
predictable**: answer **429 Too Many Requests** (RFC 6585) with `Retry-After` (seconds or a
date, RFC 9110), and advertise the budget on every response so well-behaved clients slow down
*before* hitting it. Many APIs use `X-RateLimit-Limit` / `-Remaining` / `-Reset`; an IETF httpapi
draft standardises `RateLimit` and `RateLimit-Policy` header fields. Contract decisions: limit
per **API key or account**, not per IP (NAT puts thousands of users behind one IP); separate
budgets per cost class (a search costs more than a GET; GitHub's GraphQL API charges points per
query from the sizes of its connections, section 12); count batch *items*, not requests; distinguish **429**
(your quota) from **503** (our overload: back off, it's not your fault); and make SDKs honour
`Retry-After` with jitter, or your limit becomes a synchronized retry storm (section 7).
Quotas (per day or month, tied to billing) are a product feature: expose current usage via an
endpoint, and warn by email before the cut-off rather than failing a customer's batch at 2 a.m.

## 11. Authentication and authorization

| Mechanism | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| API key | static secret in a header, looked up server-side | simple, revocable instantly, easy to scope per environment | a bearer secret: leaks via logs, repos, mobile apps; no user identity | server-to-server, developer platforms (prefix keys like `sk_live_` so secret scanners can find leaks) |
| OAuth 2.0 (RFC 6749) | user consents, client gets a short-lived access token + refresh token | delegated, scoped, revocable per app; no passwords shared | complex flows; use authorization code + PKCE (RFC 7636) for public clients | third-party apps acting for users |
| mTLS | client presents an X.509 certificate in the TLS handshake | strong, no secret in requests, identity at the transport | certificate issuance and rotation at scale | service-to-service inside a mesh, B2B links with high assurance |
| JWT access token | signed claims (`sub`, `aud`, `exp`, `scope`) verified locally (RFC 7519) | no lookup per request, works across services | can't be revoked before `exp` without a denylist; size; easy to misuse | short-lived (minutes) tokens between your own services |

**JWT pitfalls** (RFC 8725 is the IETF best-current-practice list): accepting `alg: none`;
letting the token pick the algorithm, so an RS256 public key is used as an HS256 *secret*
(key confusion, case study 15.7); not checking `aud` (a token for service A accepted by service
B); long lifetimes with no revocation path; and putting personal data in a payload that is only
base64-encoded, not encrypted. Pin the algorithm on the server, check `iss`, `aud`, `exp` and
`nbf`, and keep access tokens short-lived.

**Authorization is per object, not per endpoint.** The number one item in the OWASP API Security
Top 10 (2023) is *Broken Object Level Authorization*: `GET /v1/invoices/in_123` checks that the
caller is logged in but not that invoice 123 belongs to the caller's account. Every handler that
takes an ID must scope the lookup by the caller's tenant (`WHERE id = ? AND account_id = ?`), and
the 404-vs-403 choice should not reveal existence. Unguessable IDs help but are not access
control.

## 12. REST vs gRPC vs GraphQL, and the N+1 problem

| | REST + JSON | gRPC + protobuf | GraphQL |
|---|---|---|---|
| Contract | OpenAPI (optional), HTTP semantics | `.proto` IDL, generated stubs | typed schema, introspection |
| Transport | HTTP/1.1 or 2, text | HTTP/2, binary, bidirectional streams | usually `POST /graphql` |
| Caching | HTTP caches and CDNs work | none at HTTP level | hard (persisted queries help) |
| Evolution | additive JSON, URL/header versions | field numbers (section 9) | add fields, `@deprecated`, per-field usage telemetry |
| Fetching | fixed shapes (field masks help) | fixed messages | client selects fields |
| Home | public APIs, browsers, partners | internal service-to-service | client-facing aggregation for many UIs |
| Main risk | chatty clients | browsers need gRPC-Web | N+1 and unbounded query cost |

**The N+1 problem, measured.** `graphql_n1.cpp` resolves `users(first: 20) { posts(first: 5) {
comments(first: 3) { author { name } } } }`:

```
naive resolvers              237 SQL queries,   431 rows read, 377 objects returned
DataLoader batching            4 SQL queries,   408 rows read, 377 objects returned
DataLoader + first per key     4 SQL queries,   354 rows read, 377 objects returned
```

The 377 objects are 20 users + 75 posts + 141 comments + 141 authors (the check compares
`count_nodes` with that level-by-level count). Naive resolvers issue exactly 1 + users + posts +
comments = 1 + 20 + 75 + 141 = 237 queries (checked on 12 random queries). A **DataLoader**
(open-sourced by Facebook in 2015) collects the keys requested at one level and issues one
`WHERE fk IN (…)` per field per level, with a per-request cache: 4 queries whatever the page sizes,
identical JSON. The same walk from a REST client is 237 sequential calls (~12 s at a 50 ms RTT), or
4 rounds if each level is parallelised: the honest argument for GraphQL or a BFF.

**Batching loses the per-parent limit.** `posts(first: 5)` means five posts *per user*, but one
`SELECT ... WHERE author_id IN (…)` has no per-key `LIMIT`: the plain DataLoader reads every post
of every user and slices in memory (408 rows read here where 354 suffice; a user with 10,000 posts
costs 10,000 rows for 5 shown). Push the limit into the batched query per key:

```sql
SELECT * FROM (
  SELECT p.*, ROW_NUMBER() OVER (PARTITION BY author_id ORDER BY id) AS rn
  FROM posts p WHERE author_id IN (...)
) t WHERE rn <= 5;
-- or, with an index on (author_id, id): one index range scan per key
SELECT p.* FROM unnest(ARRAY[...]) AS k(author_id)
CROSS JOIN LATERAL (SELECT * FROM posts WHERE posts.author_id = k.author_id
                    ORDER BY id LIMIT 5) p;
```

`execute_batched` with `per_key_limit` does this: still 4 queries and identical JSON, 354
rows read (20 users + 75 posts + 141 comments + the distinct comment authors), and the check
asserts that over 12 random queries it reads exactly the rows it needs (each distinct object
once) while the plain loader over-reads in all 12. The limit now saves bytes on the wire and in
the app; inside the database the window-function form usually still reads every matching row to
number them, while the `LATERAL ... LIMIT 5` form with an index on `(fk, sort key)` reads only five
index entries per key. Cursors (`after:`) work the same way, with the cursor predicate
inside the partition.

![SQL queries per request: naive vs DataLoader, and the static cost bound](images/graphql_n1.svg)

**What to look at:** red (naive) grows with the data returned, 780 queries at $n = 50$; green stays
at 4. Purple is what the query *could* make the server load, computed by `max_objects` before
execution: every object-valued field, i.e. the product of `first` along each path summed over users,
posts, comments *and* the single `author` of each comment, $n + n^2 + 2n^3$, 252,550 at $n = 50$.
Blue is the node count as GitHub defines it (`max_nodes`): connections only, the sum over
connections of the product of `first` along the path, $n + n^2 + n^3$ = 127,550 at $n = 50$
(GitHub's own example: `repositories(first: 50) { issues(first: 10) }` = 50 + 50 × 10 = 550 nodes,
which the check reproduces). Batching fixes round trips; only a cost limit stops a client from
asking for the purple curve. Under GitHub's rules (`first`/`last` of 1–100 on every connection, at
most 500,000 nodes per call), `users(100){posts(100){comments(100){author}}}` is rejected at 100 +
10,000 + 1,000,000 = 1,010,100 nodes (2,010,100 objects counting the authors),
`users(50){posts(20){comments(10){author}}}` passes at 11,050 nodes (21,050 objects), and a list
without `first` is rejected. Counting connections only is a choice: it is simple for clients to
compute, but a field like `author` that costs a lookup per comment is free under it, so your own
limit may want `max_objects`. Also use **persisted queries** (clients send the hash of a query
registered at build time, enabling GET caching and refusing arbitrary text), depth limits and
resolver-level authorization. **When not to use GraphQL:** fixed-shape server-to-server calls
(gRPC), streaming and uploads, and public APIs where HTTP caching matters most.

### 12.1 gRPC contract semantics: deadlines, status codes, retries and flow control

A `.proto` file fixes the messages; four behaviours that callers depend on just as much live
outside it, and an interviewer who hears "we use gRPC" will ask about them.

**Deadlines, propagated and enforced.** A gRPC call has no deadline unless the client sets one,
and a call without one can hang for as long as the connection lives. Set it at the edge from the
user-facing budget (say 300 ms), and propagate the *remaining* time: the client library sends it
as the `grpc-timeout` header, the server sees it on its call context, and passing that context to
downstream calls (Go's `ctx`, Java's `Context`) gives each hop `deadline − elapsed` (keep a
margin yourself if the hop has work to do after the downstream call returns). When it expires the
caller gets `DEADLINE_EXCEEDED` and the call is **cancelled**: the server's context is cancelled
and, if it propagated the context, so are its downstream calls, so no one keeps working for a
client that has gone. Without propagation, a timed-out request still runs its whole call tree:
retries by the caller then multiply load exactly when the system is slow
([`../reliability/`](../reliability/)).

**Status codes are the retry contract.** gRPC has 17 codes; three questions decide which to
return. Can the client retry just this call? `UNAVAILABLE` (the code retry policies usually
list). Should it retry at a higher level, e.g. re-read and redo a read-modify-write? `ABORTED`.
Must it not retry until something is fixed? `FAILED_PRECONDITION` (that three-way rule is from
gRPC's own status-code guide). `RESOURCE_EXHAUSTED` is a quota or overload (back off, like HTTP
429); `INVALID_ARGUMENT`, `NOT_FOUND`, `ALREADY_EXISTS`, `PERMISSION_DENIED` and
`UNAUTHENTICATED` mean "don't retry" (HTTP 400/404/409/403/401 when transcoded); `INTERNAL` and
`UNKNOWN` may mean the server acted, so retry them only for idempotent methods.

**Retries and hedging are declared in the service config** (gRPC proposal A6), so the service
owner, not every caller, decides. Fragments for two methods and one server name:

```
writes (idempotency key in the request):
  "retryPolicy": {"maxAttempts": 3, "initialBackoff": "0.1s", "maxBackoff": "1s",
                  "backoffMultiplier": 2, "retryableStatusCodes": ["UNAVAILABLE"]}
idempotent reads:
  "hedgingPolicy": {"maxAttempts": 2, "hedgingDelay": "0.02s", "nonFatalStatusCodes": ["UNAVAILABLE"]}
per server name:
  "retryThrottling": {"maxTokens": 10, "tokenRatio": 0.1}
```

A method gets a retry policy *or* a hedging policy, not both; `maxAttempts` counts the original and
is capped at 5 by the client; backoff has ±20% jitter; the call's deadline covers all attempts; and
once response headers arrive (or a client stream outgrows the retry buffer) the call is committed
and is not retried. `retryThrottling` is a **retry budget**: each failure costs a token, each
success earns 0.1, and at or below half of `maxTokens` retries and hedges stop until successes
refill it. It takes ten successes to pay for one failure, so in a sustained failure retry traffic
stays on the order of `tokenRatio` (10%) of successful calls (the hedge storm of
[`../estimation/`](../estimation/) section 9.4 is what it prevents). Hedging duplicates work on the
server, so declare it only for idempotent reads, and check your language: A6 lists hedging as not
implemented in Go and C-core (which Python, Ruby and C++ wrap).

**Streaming has flow control, which is backpressure.** Each HTTP/2 stream and each connection
has a receive window (65,535 bytes initially, widened by `WINDOW_UPDATE`; several gRPC
implementations size it dynamically from the measured bandwidth-delay product). A consumer that
stops reading stops granting window, and the sender's `Send` blocks: memory stays bounded *if*
the application does not buffer around it. Design long-lived streams for that: bounded send
queues, a maximum message size (4 MB by default on receive in most implementations), keepalives
so dead peers are noticed, a resume token so a reconnect continues where it stopped, and a max
connection age so L4-balanced streams rebalance ([`../networking/`](../networking/) section 6).

## 13. Gateways, BFFs and read-after-write consistency

An **API gateway** is the policy enforcement point in front of your services: TLS termination,
authentication, rate limits and quotas, request IDs, routing and canaries, size limits, protocol
translation (JSON to gRPC). Keep business logic out of it, or it becomes a distributed monolith.
A **backend for frontend (BFF)** is a thin aggregation service per client (iOS, web), owned by
the client team, that turns the N round trips of section 12 into one call shaped for a screen;
Netflix's device-specific adapters and later GraphQL federation are classic examples (15.5, and
[`../architecture/`](../architecture/)).

**Read-after-write through an API.** A user creates a comment, lists comments, and a replica
lagging 200 ms ([`../replication/`](../replication/)) doesn't show it. Fixes, cheapest first:
return the **created resource in the 201** so the client renders it without re-reading; route a
user's reads to the primary for a few seconds after a write; or return a **consistency token**
(commit LSN or version) and serve reads only from replicas caught up to it (Google's Zanzibar
calls its token a "zookie"). Whatever you choose, document it: "List may not reflect writes from
the last few seconds" is a contract too.

## 14. SDKs, deprecation and the API lifecycle

- **SDKs encode your best practices:** automatic idempotency keys, retries with jitter that
  honour `Retry-After`, pagination as an iterator, constant-time webhook verification. Most
  clients never read your docs on these topics; they use the SDK.
- **Measure before you deprecate:** log API version, endpoint, SDK version and fields used per
  key, so "who still calls v1 `/charges` with `source=`?" is a query, not a guess.
- **Announce in the protocol:** the `Sunset` header (RFC 8594) carries the retirement date, the
  `Deprecation` header (RFC 9745, 2025) the deprecation date, a `Link` with `rel="deprecation"`
  points at the migration guide; and email the owners of keys still using the old path.
- **Brownouts:** switch the deprecated endpoint off for short announced windows weeks before the
  end, so forgotten integrations fail during business hours while you can still help.
- **Policy:** publish deprecation notice periods (e.g. 12 months for GA APIs) and stability
  levels (alpha/beta/GA). It is what lets customers trust you enough to build on you.

## 15. Case studies

### 15.1 Stripe: idempotency keys for payments

- **Context:** an API that moves money for millions of businesses, called over every kind of
  network, by SDKs that retry.
- **Problem:** a timed-out `POST` is ambiguous (section 3): not retrying loses revenue,
  retrying blindly double-charges.
- **What they did:** mutating requests accept an `Idempotency-Key`; the first result is saved
  once the endpoint starts executing and replayed for retries; parameters are compared with the
  original; keys can be pruned after 24 h; SDKs generate keys and retry with backoff and jitter.
  Brandur Leach's Postgres design adds atomic phases and recovery points (3.2). Toy version:
  `IdempotencyStore`, `PaymentServer`.
- **Trade-off / what it cost:** a key store on the write path, a bounded retry window, and the
  need for every downstream call to be idempotent too.
- **Lesson for your interviews:** "Every mutating endpoint takes a client-generated key, inserted
  atomically in the same database as the effect and passed downstream."
- **Source:** Brandur Leach, *Designing robust and predictable APIs with idempotency*, Stripe
  blog, 2017; *Implementing Stripe-like Idempotency Keys in Postgres*, brandur.org, 2017; Stripe
  API reference, "Idempotent requests".

### 15.2 Amazon EC2: client tokens

- **Context:** `RunInstances` launches virtual machines: a duplicate is a real bill.
- **Problem:** SDKs and customers retry on timeouts.
- **What they did:** the API accepts a caller-provided `ClientToken`; a retry with the same
  token returns the original result, and reusing it with different parameters fails with
  `IdempotentParameterMismatch` (our 422). The Builders' Library article generalises it: the
  caller supplies a request identifier, the service records it atomically with the mutation and
  returns a semantically equivalent response to retries.
- **Trade-off / what it cost:** an extra parameter on every mutating call and a token store;
  callers must keep the token across their own crashes.
- **Lesson for your interviews:** "Idempotency is designed into the contract, not bolted onto a
  retry library."
- **Source:** Malcolm Featonby, *Making retries safe with idempotent APIs*, Amazon Builders'
  Library; Amazon EC2 API reference, "Ensuring idempotency".

### 15.3 Slack: from offsets to cursors

- **Context:** list methods (channels, users, messages) over workspaces that grew from dozens to
  hundreds of thousands of members.
- **Problem:** offset/page pagination got slower with depth and inconsistent under change.
- **What they did:** cursor-based pagination: a `limit` parameter and an opaque `next_cursor`
  in `response_metadata`, empty on the last page (toy: `CursorCodec`, `list_items`).
- **Trade-off / what it cost:** no random page access; a migration with both styles live.
- **Lesson for your interviews:** "Lists are cursor-paginated from day one with opaque tokens."
- **Source:** *Evolving API Pagination at Slack*, Slack Engineering blog, 2017.

### 15.4 Stripe: date-based versions with a compatibility layer

- **Context:** tens of thousands of integrations written once and rarely touched again.
- **Problem:** keep improving the API without breaking anyone and without a big-bang `/v2`.
- **What they did:** versions are named by date; an account is pinned to the version current at
  its first request and can override per request with `Stripe-Version`. The code implements only
  the latest version; each breaking change is a "version change" module that transforms
  responses back to older versions, applied in sequence. Webhooks render at the account's
  version.
- **Trade-off / what it cost:** an ever-growing chain of transformations to maintain and test;
  behaviour changes are harder to express than shape changes.
- **Lesson for your interviews:** "Pin clients to the version they integrated against and
  translate at the edge: breaking changes become opt-in upgrades."
- **Source:** Brandur Leach, *APIs as infrastructure: future-proofing Stripe with versioning*,
  Stripe blog, 2017.

### 15.5 Facebook and Netflix: GraphQL, DataLoader and federation

- **Context:** Facebook's native iOS News Feed (around 2012) needed nested data in one round
  trip; Netflix's studio apps later needed one graph over many domain services.
- **Problem:** REST over-fetched or needed many sequential mobile round trips; later a single
  GraphQL server owned by one team became a bottleneck.
- **What they did:** Facebook created GraphQL (open-sourced 2015, GraphQL Foundation 2018) and
  open-sourced DataLoader (`execute_batched`). Netflix, after a 2012 redesign around
  device-specific API adapters, moved its studio API to federated GraphQL: domain teams own
  subgraphs composed by a gateway.
- **Trade-off / what it cost:** query-cost limits, persisted queries and resolver authorization
  become mandatory; HTTP caching mostly disappears; federation adds governance.
- **Lesson for your interviews:** "GraphQL moves the N+1 from the client's network to my
  database: I batch with DataLoader and bound cost before executing."
- **Source:** *GraphQL: A data query language*, Facebook Engineering, 2015; graphql/dataloader;
  *How Netflix Scales its API with GraphQL Federation*, Netflix TechBlog, 2020; Daniel Jacobson,
  *Embracing the Differences: Inside the Netflix API Redesign*, Netflix TechBlog, 2012.

### 15.6 Outage: the Facebook iOS SDK crashes of 2020

- **Context:** the Facebook SDK for iOS, embedded in many popular apps, fetches configuration
  from Facebook's servers at app start.
- **Problem:** in May 2020, and again in July 2020, a server-side change delivered data the SDK
  did not handle, and apps embedding it (widely reported examples: Spotify, Pinterest, TikTok)
  crashed at launch for many iOS users, though the apps themselves had changed nothing.
- **What they did:** reverted the server-side change within hours; the incidents fuelled an
  industry discussion about SDKs that trust server responses.
- **Trade-off / what it cost:** hours of outage for third-party apps.
- **Lesson for your interviews:** "A response shape that clients parse is a contract, even for
  config endpoints: clients treat unexpected data as recoverable, and servers roll out shape
  changes gradually, like code." (Section 9.)
- **Source:** facebook-ios-sdk GitHub issues and Facebook's public statements, May and July
  2020 (no formal public postmortem; treat the mechanism as reported).

### 15.7 Security incident class: JWT `alg: none` and key confusion

- **Context:** a JSON Web Token names its own signature algorithm in its header.
- **Problem:** in 2015 Tim McLean showed that several JWT libraries trusted that header: tokens
  with `alg: none` were accepted unsigned, and tokens HMAC-"signed" with the server's RSA
  *public* key were accepted by servers expecting RS256.
- **What they did:** libraries began requiring the caller to specify the allowed algorithms;
  the lessons are collected in RFC 8725 (JWT Best Current Practices, 2020).
- **Trade-off / what it cost:** breaking library changes and coordinated upgrades.
- **Lesson for your interviews:** "The server decides how a token is verified and checks
  `aud`, `iss` and `exp`; the token never chooses." (Section 11.)
- **Source:** Tim McLean, *Critical vulnerabilities in JSON Web Token libraries*, Auth0 blog,
  2015; RFC 8725.

## 16. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Retries | "POST isn't idempotent, add an idempotency key" | atomic insert, fingerprint, 409/422, TTL sized from retry windows | key propagated end to end; which effects can't be made idempotent and how reconciliation covers them; one org-wide convention in every SDK |
| Pagination | cursor instead of offset | keyset index matching filters + sort, tiebreaker, opaque signed tokens | which list/filter combinations are *allowed* (each is an index forever); export/sync APIs as separate products |
| Evolution | "version it: /v2" | additive-change rules, expand/contract, contract tests | a versioning *policy* (pinning, translation layers, deprecation telemetry, brownouts) that lets 100 teams ship without breaking 10,000 integrations |
| Protocol choice | REST vs gRPC vs GraphQL pros/cons | gRPC inside, REST/GraphQL at the edge, BFF per client | where the API boundary sits relative to team boundaries (Conway); who owns the gateway and schema governance |
| Operability | error codes, logging | request IDs, per-key usage metrics, rate-limit headers | API as a product: SLOs per endpoint, usage-based deprecation, cost per call |

- **The question behind "design the API"** is "will this survive retries, growth and change?"
  Say which endpoints are idempotent and how, how lists paginate, and what can never change once
  shipped (IDs, field numbers, error codes): those are one-way doors; the implementation behind
  them is a two-way door ([`../principal/`](../principal/)).
- **Cost at scale.** A 24-hour key TTL at 10,000 writes/s is ~864 million records, ~0.9 TB at
  1 KB each. A 1-hour TTL is 24× cheaper but breaks clients that retry after reconnecting
  tomorrow: decide with data on real retry delays.
- **How it ages.** In three years the deep offset pages, the unindexed filter and the
  undocumented field someone parses are each a migration project; keyset cursors, opaque tokens
  and "ignore unknown fields" cost nothing on day one.
- **Blast radius.** A server-side change that clients parse deploys to every client at once
  (15.6): roll out response-shape changes behind flags, like code.
- **Org design.** A style guide, linters on OpenAPI/proto in CI, shared SDK generation and a
  review of public surface area scale better than heroics: the principal's leverage is the
  convention, not the endpoint.

## 17. Practical tips, debugging and common interview mistakes

- **"Customers report double charges after we added retries."** Look for a non-idempotent
  `POST` retried by the SDK, the load balancer or a proxy (some retry on connection reset);
  a key store with check-then-act (section 3.1); or a key that isn't passed downstream (3.2).
- **"Users see the same item twice in their feed."** Offset pagination over a newest-first list
  (section 4), keyset over a mutable sort key such as `updated_at` (edits move rows across the
  cursor), or keyset without an `id` tiebreaker (which *skips* instead).
- **"The export job got slower every week until it timed out."** Offset pagination: cost is
  quadratic in table size.
- **"Webhook signatures fail for some events only."** The receiver verifies re-serialised JSON
  instead of raw bytes, or clocks drift beyond the tolerance, or the secret was rotated without
  dual signing.
- **"Edits vanish."** Blind `PUT` of a whole document (section 8), or an old client that `PUT`s
  without a field it doesn't know, nulling it. Use `PATCH` with an update mask and `If-Match`.
- **"A deploy of the server broke old mobile apps."** A removed or retyped field, a new enum
  value in an exhaustive `switch`, or a field number reused (section 9).

Interview mistakes: designing endpoints without saying which are idempotent; `GET /items?page=3`
on a feed; returning `200` with `{"error": ...}`; inventing `v2` for an additive change;
"we'll use GraphQL" with no word on N+1 or cost limits; forgetting auth *per object*; and never
mentioning what happens on the second attempt.

## 18. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Safe vs idempotent: define both. Is `DELETE` idempotent if the second call returns 404?
   <details><summary>Answer</summary>

   Safe (GET, HEAD) requests no state change. Idempotent means N identical requests have the
   same effect on server *state* as one (PUT, DELETE; not POST, not PATCH in general). Yes: the
   state (gone) is the same; idempotency is about effects, not responses.

   **Follow-up:** Is `PATCH` idempotent, and can you make it so? — A JSON Merge Patch that sets
   fields to values is idempotent; patches with relative operations (increment a counter, JSON Patch
   `add` to the end of an array) are not. Make the risky ones conditional with `If-Match` (a replay
   gets 412 and the client re-reads) or accept an idempotency key.

   </details>

2. [Senior] Why can't the client just "check whether the payment went through" before retrying?
   <details><summary>Answer</summary>

   It can't name the payment it never got a response for, unless it sent its own identifier,
   which is an idempotency key under another name. And the check races with an original that may
   still be executing.

   **Follow-up:** The client already sends its own `order_id`. Do you still need an idempotency key?
   — For creation, a unique constraint on the business key (or `PUT /orders/{order_id}`) gives
   idempotency for free and never expires. What it does not give you is response replay and
   body-mismatch detection: decide whether a second create with different parameters is a 409
   conflict or an update, and return the original resource either way.

   </details>

3. [Senior] Derive the expected charges per payment for a blind-retrying client when requests and
   responses are each lost with probability $p$.
   <details><summary>Answer</summary>

   Count only the attempts that reach the server: each charges the card, and each is the last one
   with probability $1-p$ (its response gets through). So the number of charges is geometric (tries
   until the first success) with mean $E = 1/(1-p)$ (1.25 at $p = 0.2$). A second charge happens exactly when the first response
   is lost: probability $p$. Simulated: 1.253 and 20.2%.

   **Follow-up:** Requests and responses are lost with different probabilities $p_{req}$ and
   $p_{resp}$. What changes? — Only response loss creates duplicates: an attempt that reaches the
   server is the last one with probability $1-p_{resp}$, so the charges are geometric and
   $E[\text{charges}] = 1/(1-p_{resp})$, $P(\ge 2) = p_{resp}$. Request loss only costs latency.
   That is why the fix lives at the server (dedupe), not in the network.

   </details>

4. [Senior] Walk through an idempotency-key implementation and its possible outcomes.
   <details><summary>Answer</summary>

   Atomically insert `(account, key) → IN_FLIGHT + fingerprint`. New: run, store status and body,
   mark DONE. DONE with the same fingerprint: replay. IN_FLIGHT with a fresh lock: 409. Different
   fingerprint: 422. Expired lock: take over and re-run (safe only if effects are idempotent
   downstream). After the TTL: new. Validation failures before any effect are not stored.

   **Follow-up:** The effect lives in a different database from your key store. What breaks? — You
   lose the single transaction: the process can die between the effect and `DONE`. Record intent
   with the key first, pass a derived key to the effect so its own dedupe covers retries, and on
   lock expiry reconcile (ask the effect's store whether key k happened) before re-running. Or move
   the key table into the effect's database.

   </details>

5. [Senior] Why must the key insert be atomic, and how do you make it so?
   <details><summary>Answer</summary>

   Otherwise two concurrent duplicates both see "absent" and both execute (114 of 150 races
   double-charged). Use a unique constraint / `INSERT ... ON CONFLICT DO NOTHING` in the same
   database as the effect, Redis `SET NX`, or a conditional put.

   **Follow-up:** You use Redis `SET NX` as the key store and Postgres for payments. What can still
   go wrong? — Redis is not in the payment's transaction: an eviction or a failover with
   asynchronous replication can forget a key and a retry executes again. Use Redis as a fast path at
   most, and keep a unique constraint on the key (or the business key) in Postgres as the
   authoritative dedupe.

   </details>

6. [Staff] The server charges, then crashes before storing the response. What happens on retry?
   <details><summary>Answer</summary>

   The key stays IN_FLIGHT, retries get 409 until the lock expires, then the handler re-runs.
   Prevent a second charge with one transaction for effect + key (local effects), a derived key
   passed downstream, or intent + reconciliation. Simulated: 101/2,000 double-charged without
   propagation, 0 with.

   **Follow-up:** The downstream processor has no idempotency support at all. — Reconcile: persist
   the intent and your own reference before calling, put the reference in the call (metadata), and
   on recovery search the downstream by that reference before charging again. Ambiguous cases go to
   a queue for a human, and the missing idempotency contract becomes a vendor-selection criterion.

   </details>

7. [Staff] How long do keys live and how big is the store?
   <details><summary>Answer</summary>

   Longer than any client's retry horizon (Stripe documents pruning after 24 h). Size = write QPS
   × TTL × record size: 1,000/s × 86,400 s × 1 KB ≈ 86 GB, partitioned, expired by TTL. After
   expiry a retry re-executes, so the TTL is part of the contract.

   **Follow-up:** A phone retries three days later after being offline, and your TTL is 24 h. — The
   key has expired, so the request executes again: a duplicate the contract allowed. Either extend
   the TTL for that client class (cost: QPS × TTL) or tie the operation to a business key with a
   permanent unique constraint, so late retries hit the constraint and get the original result.

   </details>

8. [Senior] Why is offset pagination slow at depth, and what does a full export cost?
   <details><summary>Answer</summary>

   Skipped rows are still produced: a page at offset $d$ reads $d + L$ rows; exporting $N$ rows
   reads $\approx N^2/(2L)$, 2,505,000 for 10,000 rows at $L = 20$ (250× keyset).

   **Follow-up:** An admin console really needs "jump to page 500". How do you serve it cheaply? —
   Keep a sparse index of bookmarks (every 1,000th key) so page k seeks to the nearest bookmark and
   reads forward, or use a deferred join (offset over a narrow covering index, then fetch 20 full
   rows), which is cheaper but still O(depth). Cap the depth either way.

   </details>

9. [Staff] How does offset pagination duplicate and skip rows, and why doesn't keyset?
   <details><summary>Answer</summary>

   Inserts before the reader's position shift rows down (duplicates), deletes shift them up
   (skips); with enough inserts at the top the reader never finishes. Keyset's boundary is a value
   `(key, id)`, so inserts and deletes elsewhere can't move it: 0 and 0 over 17,091 stable rows,
   **but only if the sort key is immutable**. Sort by `updated_at` and every edit moves a row across
   the cursor: 237 duplicates and 255 skips over 30 traversals in the check.

   **Follow-up:** The product wants "recently updated first" with infinite scroll. — Paginate on an
   immutable key and re-sort only within a page; or put a snapshot version in the token and serve
   every page as of it; or, for sync clients, order by `updated_at` ascending so edited rows land
   after the cursor (re-delivered, never skipped) and have the client dedupe by id.

   </details>

10. [Senior] What's wrong with `WHERE created_at < :t ORDER BY created_at DESC LIMIT 20`?
    <details><summary>Answer</summary>

    `created_at` isn't unique: rows sharing the boundary value are skipped even with no writes
    (196 of 1,830 rows in the demo). Add `id` to the ORDER BY, index and cursor.

    **Follow-up:** Many rows share each `created_at` (a bulk import stamped 50,000 rows with the
    same second) and you can't change the index this week. Workaround? — Split the boundary into
    two queries that each use the existing index: first `created_at = :t AND id < :id ORDER BY id
    DESC LIMIT 20` (the index finds the tie group; sorting it by `id` in memory is bounded by the
    group size, so a 50,000-row group costs a 50,000-row read per page: tolerable for a week, not
    forever), then, only if that returned fewer than 20, `created_at < :t ... LIMIT` the rest.
    Ship the `(created_at, id)` index next, which turns the tie group into an index range.

    </details>

11. [Senior] Why opaque, signed page tokens? What goes inside?
    <details><summary>Answer</summary>

    Opaque so sort, index and storage can change; HMAC-signed so positions can't be forged;
    bound to a query hash; versioned and optionally expiring. Signed isn't encrypted: encrypt
    if clients must not read it.

    **Follow-up:** A partner wants to build page tokens themselves to resume from a timestamp. —
    Give them a documented filter instead (`updated_after=...`), which is part of the contract, and
    keep `page_token` opaque. They start a query with the filter and paginate with your tokens; you
    keep the freedom to change the token format.

    </details>

12. [Staff] A PM wants "page 1 of 4,312" on a 50M-row list. Your answer?
    <details><summary>Answer</summary>

    An exact filtered count is a scan per request and stale at once. Offer `has_more`, an
    estimate from statistics or a periodic count, or "10,000+". Random access only with a depth
    cap; feeds don't need it.

    **Follow-up:** The count drives billing ("you have 4,312 invoices"), so it must be exact. — Then
    it is a different query with its own SLO: maintain the count transactionally (or from CDC into
    an aggregate table) per account and filter used for billing, instead of a `COUNT(*)` on every
    page request.

    </details>

13. [Staff] Design the API for a 10-minute report export.
    <details><summary>Answer</summary>

    `POST /v1/exports` + idempotency key → 202 + `Location: /v1/operations/op_1`; the operation
    has `done`, progress metadata, and `response` (presigned, expiring URI) or `error`. Suggest a
    poll interval, offer a webhook, support cancel, keep operations for a retention period.

    **Follow-up:** The export is 50 GB and the client's download dies at 80%. — Serve it from object
    storage through a presigned URL that supports HTTP Range requests so the client resumes, or
    split it into parts with a manifest and a checksum per part. Never stream 50 GB through the API
    tier.

    </details>

14. [Senior] How do you sign webhooks, and why include a timestamp?
    <details><summary>Answer</summary>

    HMAC-SHA256 with a per-endpoint secret over `t + "." + raw_body`, sent as `t=…,v1=…`;
    the receiver recomputes over raw bytes, compares in constant time and rejects
    $\lvert now - t \rvert > 300$ s, which defeats replays. Several `v1` values allow secret rotation.

    **Follow-up:** The receiver sits behind a proxy that re-serialises JSON, and signatures fail. —
    Verify where the raw bytes still exist (at the edge, before the proxy) or configure the proxy to
    pass the body through untouched. Signing a "canonical" JSON is fragile; the industry standard is
    the raw body.

    </details>

15. [Senior] Why is `received_sig == expected_sig` a vulnerability?
    <details><summary>Answer</summary>

    Early exit leaks the length of the matching prefix through timing, so a signature can be
    found one character at a time: 1,024 queries for hex HMAC-SHA256 instead of $2^{256}$. Use a
    constant-time compare (`CRYPTO_memcmp`, `crypto.timingSafeEqual`, `subtle.ConstantTimeCompare`).

    **Follow-up:** A constant-time compare with inputs of different lengths: does it leak? — Yes, the
    length, but not the contents: Go's `ConstantTimeCompare` returns 0 at once when the lengths differ,
    Node's `timingSafeEqual` throws. An HMAC's length is public anyway; for secrets of variable length,
    compare fixed-length digests of them instead.

    </details>

16. [Staff] A receiver was down 30 minutes with 10,000 deliveries pending. Design the retries.
    <details><summary>Answer</summary>

    Capped exponential backoff for ~3 days **with jitter**, per-endpoint queues and concurrency
    limits. Without jitter the simulation delivered only 1,250 of 10,000 (every wave hit a 50
    req/s receiver at once); with equal jitter the peak was 22 req/s and all arrived in 61 min.

    **Follow-up:** One customer has 2 million events pending after a week-long outage. — Push stops
    being the right channel: rate each endpoint by its observed capacity (back off on 5xx, ramp on
    2xx), auto-disable after days of failure with an email, and offer a pull API ("events since
    cursor") or a replay from the event log so the customer catches up at their own pace.

    </details>

17. [Staff] Webhooks are at-least-once and unordered. What must a receiver do?
    <details><summary>Answer</summary>

    Verify, enqueue, return 2xx fast; dedupe on event ID in the same transaction as the effect;
    apply only newer versions, or re-fetch the object. Last-arrival-wins left 8 of 20 objects
    stale and sent 10 duplicate emails.

    **Follow-up:** Order matters across objects (the invoice is paid before the subscription
    renews), and per-object versions don't capture it. — Send thin events and let the receiver fetch
    current state; or give events a per-account sequence number so receivers process one account in
    order, buffering gaps; or design the receiver so that order doesn't matter. Internally,
    partition the event log by account.

    </details>

18. [Staff] ETags and `If-Match`: how do they work, and when do you use something else?
    <details><summary>Answer</summary>

    Writes carry the ETag read earlier; the server applies them only if unchanged, else 412
    (428 if the header is required). Blind PUTs lost 300 of 400 increments. On a hot object
    (9.6 requests per write at 32 clients) use an atomic server-side operation or a mergeable
    type instead.

    **Follow-up:** Existing clients don't send `If-Match` and you can't break them. Migration? —
    Accept writes without it at first and log every write that would have returned 412, to size the
    lost-update problem. Have the SDKs send it automatically, then require it (428) per new API
    version or per client behind a flag.

    </details>

19. [Senior] Which API changes are backward compatible?
    <details><summary>Answer</summary>

    Safe: new optional inputs with old-behaviour defaults, new response fields (clients must
    ignore unknown fields), new endpoints. Breaking: removing, renaming or retyping fields, new
    required inputs, tighter validation, changed defaults, new enum values for exhaustive
    clients, changed pagination or error codes.

    **Follow-up:** You must add an enum value that old apps `switch` on exhaustively. How? — Gate it
    on capability: send the new value only to clients that declare support (version header or
    capability flag) and map it to an existing value or `UNKNOWN` for the rest. Document enums as
    open so the next value is not a breaking change.

    </details>

20. [Senior] Why does protobuf forbid reusing a field number?
    <details><summary>Answer</summary>

    Fields are identified on the wire only by number and wire type; a reused number decodes old
    data into the new field silently (old `email` became `phone`). `reserved 3;` makes the
    compiler reject reuse.

    **Follow-up:** A team wants to change `int32 count` to `int64`. Safe? — On the wire `int32`,
    `int64`, `uint32`, `uint64` and `bool` are all varints and protobuf documents them as
    compatible, but an old reader truncates a value that doesn't fit 32 bits, silently. Changing to
    `sint64` is incompatible (zigzag encoding). Safe only while values fit; a new field is cleaner.

    </details>

21. [Staff] A consumer replays a 90-day Kafka topic after a deploy and starts writing phone numbers
    that look like email addresses. Your registry runs in BACKWARD mode. What happened, and what
    do you change?
    <details><summary>Answer</summary>

    BACKWARD compares a new schema only with the *latest* version. Someone dropped `email` (#3)
    without reserving it, and later added `phone` as #3: each step was compatible with its
    predecessor, so both registered, but data written by the first version decodes `email` as
    `phone` (section 9.1: `register_all("BACKWARD", ...)` registers 3/3,
    `BACKWARD_TRANSITIVE` 2/3). Switch topics whose retention or replays span several versions to
    BACKWARD\_TRANSITIVE (or FULL\_TRANSITIVE if producers and consumers deploy independently),
    add `reserved` to the schema lint, and rewrite the corrupted output by replaying with each
    record decoded by the schema it was written with (registry wire formats prefix every record
    with its schema ID).

    **Follow-up:** Transitive checks now block a legitimate cleanup: you want to drop a field
    nobody reads, but 3-year-old events still carry it. How do you move on? — Compatibility only
    has to cover data that can still be read: shorten retention or compact/rewrite old segments into
    the current schema (a backfill job), then start a new subject (or topic) whose history begins
    at the rewritten version, and cut consumers over. Transitivity is a promise about retained
    history, so shrinking the history is the lever, not weakening the mode.

    </details>

22. [Staff] A request crosses 3 gRPC hops with a 300 ms budget at the edge. Set deadlines,
    retries and status codes.
    <details><summary>Answer</summary>

    Set a 300 ms deadline at the edge and pass the incoming context to every downstream call, so
    each hop sees `deadline − elapsed` (`grpc-timeout`) and everything is cancelled when the
    client gives up. Retry only `UNAVAILABLE`, only at **one** layer (retries at 3 layers with 3
    attempts each are 27 calls at the bottom), with `maxAttempts` 2–3, jittered backoff and a
    `retryThrottling` budget; hedge only idempotent reads, after ~p95. Return `ABORTED` for
    conflicts the caller should redo, `FAILED_PRECONDITION` for state that must be fixed first,
    `RESOURCE_EXHAUSTED` for quotas, and never let a retry outlive the propagated deadline.

    **Follow-up:** p99 is fine but under a partial outage the bottom service's load triples. Why,
    given you retry at one layer? — Application retry loops wrapped around a library retry or
    hedging policy still multiply, clients outside the mesh may retry on their own, and
    without propagation each hop restarts its own timer, so abandoned calls keep running. Check
    retry counts per layer in traces, enforce the budget per server name, propagate deadlines
    and make servers drop work whose deadline has passed before starting it.

    </details>

23. [Principal] Your company exposes REST publicly and gRPC internally, and three product teams now want
    GraphQL. What is your protocol strategy?
    <details><summary>Answer</summary>

    Keep REST for public and partner APIs (HTTP caching, universality, simple auth) and gRPC between
    services (codegen, streaming, compact encoding, deadlines). Allow GraphQL as a client-facing
    aggregation layer (a BFF) over the gRPC services, not as a second public API or one server per
    team: one schema with owners per domain, DataLoader, cost limits and persisted queries from day
    one.

    **Follow-up:** A year later the single GraphQL gateway is a bottleneck owned by one team. —
    Federate: each domain team owns a subgraph and its resolvers, a gateway composes them, and
    schema checks in CI block breaking changes. That is the path Netflix described for its studio
    API (15.5); the cost is governance and a composition layer you must operate.

    </details>

24. [Staff] What is GraphQL's N+1 problem, and is DataLoader enough?
    <details><summary>Answer</summary>

    Per-parent resolvers issue 1 + users + posts + comments queries (237 for one request);
    DataLoader batches per level (4). Not enough: also static cost limits (required `first`,
    max 100, node limits like GitHub's 500,000), depth limits, persisted queries.

    **Follow-up:** DataLoader now sends one `IN` list with 5,000 ids and the database chokes. — Cap
    the batch (chunks of 500–1,000 keys), index the foreign key, and keep a per-request cost limit
    so a query can't ask for 5,000 parents in the first place. For very wide fan-outs a
    purpose-built join in one resolver beats generic batching.

    </details>

25. [Staff] A user creates a comment and the next list doesn't show it. Fix it.
    <details><summary>Answer</summary>

    The list reads a lagging replica or cache. Return the object in the 201; read from the
    primary briefly after a user's write; or return a consistency token (LSN/version) and serve
    reads only from replicas caught up to it. Document the guarantee.

    **Follow-up:** You return the object in the 201, but the user's other device lists comments and
    misses it. — The fix must not live in the client: store the user's last-write position (LSN or
    version) server-side and route that user's reads, from any device, to a replica caught up to it,
    or to the primary for a few seconds after their write.

    </details>

26. [Principal] 200 services with inconsistent APIs. What do you do?
    <details><summary>Answer</summary>

    A style guide based on something proven (AIPs), linters in CI on OpenAPI/proto files, shared
    libraries and generated SDKs implementing the hard parts once, applied to new and changed
    endpoints first (no big-bang rewrite), central review of public surface area only, and
    adoption metrics.

    **Follow-up:** Teams push back: "the style guide slows us down." — Make the paved road faster
    than the alternative: generators, linters with autofix, templates, a review SLA measured in
    hours, and an exception process with a written decision. Enforce strictly only on public surface
    and measure adoption and lead time, so the debate is about data.

    </details>

27. [Principal] A breaking change to an API with 10,000 integrations. Plan it.
    <details><summary>Answer</summary>

    First try to make it additive (expand/contract). Otherwise: per-account version pinning
    with a translation layer, or a new major version; per-key usage telemetry; migration guide
    and SDK support; `Deprecation` and `Sunset` headers and emails; brownouts; a published end
    date per the deprecation policy; and a budget for the long tail.

    **Follow-up:** Six months after the sunset date, 3% of traffic still uses v1, including a top-10
    customer. — Don't flip the switch blindly: reach those accounts directly, run brownouts of
    increasing length, and offer engineering help. Compare revenue at risk with the cost of keeping
    v1 alive (often a translation layer) and, if needed, extend for that customer under a contract
    with a new date.

    </details>

28. [Staff] The comments table is sharded 64 ways by `comment_id`, and "list a post's comments,
    newest first" must paginate. Design it.
    <details><summary>Answer</summary>

    Keyset on a global `(created_at, id)`: each shard answers `WHERE post_id = ? AND (k, id) <
    cursor LIMIT L`, the service merges 64 sorted streams, returns the top $L$, and signs the
    last `(k, id)` into the token: at most $64L$ rows per page at any depth. Offset would read
    $64(d + L)$. The better fix is the partition key: shard comments by `post_id` so one post's
    comments live on one shard (a hot post then needs its own handling), turning a 64-way
    scatter-gather into one indexed seek.

    **Follow-up:** After you shard by `post_id`, a viral post with 2 million comments makes one
    shard hot. — Sub-partition hot posts by `(post_id, time bucket)` so writes and recent reads
    spread, keep keyset pagination within and across buckets, cache the first pages, and rate-limit
    writes per post. That is the bucketing Discord applied to channels
    ([`../partitioning/`](../partitioning/)).

    </details>

## 19. Exercises

1. **Break the fingerprint.** In `IdempotencyStore::begin`, delete the `rec.fingerprint != fp`
   line. Predict which check fails and what a client now receives for a reused key. Then
   restore it and instead delete the `Outcome::InFlight` line (a duplicate takes over immediately):
   which check fails, and in roughly how many of the 150 races?
   <details><summary>Observed</summary>

   Without the fingerprint line one check fails, "201, replay 201, other body 422, ...": the
   statuses become `[201, 201, 201, 400, 201, 409, 201]`, i.e. a reused key with a *different*
   body gets 201 and the first request's stored response (a receipt for a payment it did not
   make), silently. Without the `InFlight` line two checks fail: "N concurrent duplicates ->
   exactly one charge" (its detail reads "150 races, 744 requests, N = 2..8; 138 of 150 races
   charged more than once, 368 extra charges"; the 12 that escape are interleavings in which no
   duplicate reached `begin` while the record was still in flight, so every duplicate got a replay)
   and the status-sequence line (the in-flight duplicate gets 201 instead of 409).

   </details>
2. **Break the cursor.** In `keyset_page`, change `std::upper_bound` (the first entry after the
   cursor) to `std::lower_bound` (the first entry at or after it): duplicate or skip, and which check?
   Then make `CursorCodec::decode` skip the query-fingerprint test and see which token rejection
   disappears.
   <details><summary>Observed</summary>

   `lower_bound` starts each page *at* the cursor row instead of after it, so every page repeats
   the previous page's last row: duplicates, not skips. Three lines fail: "keyset pagination: no
   duplicates, no skipped stable rows" (dup 9,248 and skip 83 over 60 traversals), "without mutations
   both methods return exactly the sorted table" and "list_items: page_size+1 trick ends exactly at
   the last row" (142 pages instead of 125). Skipping the fingerprint test fails one line, "page
   tokens reject forged position, bad tag, garbage, other query, expiry" (4/5 rejected): a token from
   `status=open` is now accepted for `status=closed`, and its position means nothing there.

   </details>
3. **Break the receiver.** In `SafeReceiver::handle` (`webhooks.hpp`), assign the state unconditionally
   (drop the version comparison), and separately remove the `seen` check. Which causes stale
   state and which duplicate emails?
   <details><summary>Observed</summary>

   Each change fails the same line, "receiver with event-id dedupe + version check converges, one
   effect per event", for different reasons. Without the version check the final state is stale
   in **40/40** streams (a late, older event overwrites a newer one) but no email is duplicated.
   Without the `seen` check the state is right in every stream (the version check still
   discards old events) but all 40 streams send extra emails, **515** in total: duplicates are a
   side-effect problem, reordering is a state problem, and each needs its own defence.

   </details>
4. **Recovery points.** Give `PaymentServer` Brandur-style atomic phases: store a recovery point
   on the record after the charge and skip completed phases on `Recovered`. Success criteria:
   with `.propagate = false` and the check's crash rate, double charges fall from **101 of 2,000**
   (the negative-control line today) to **0 of 2,000**, all 2,000 requests answered; add it as a
   check.
5. **Snapshot pagination.** Put a snapshot version in page tokens and keep row versions in
   `Table` so a traversal sees the table as of its first page. Success criteria: under the
   mutating-sort-key workload that today gives **dup 237, skip 255** (keyset) and the offset
   workload (**dup 3,732, skip 681**), pages concatenate to *exactly* the initial table (0/0)
   in every traversal; report the extra rows kept as versions per traversal.
6. **429 with Retry-After.** Put a token bucket ([`../reliability/`](../reliability/)) of 100
   req/s with a burst of 20 in front of `PaymentServer`, and 10 clients offering 20 req/s each
   for 10 s. Success criteria: about 100 × 10 + 20 = **1,020** admitted (±2%) in both runs; the
   client that honours `Retry-After` with jitter needs ≤ **1.2 attempts per success**, the one
   that retries immediately ≥ **2**; add both as checks.
7. **Nested messages.** Add a nested `message` type and packed repeated varints to
   `schema_evolution.hpp`. Success criteria: the protobuf documentation's examples byte for byte
   (a nested `Test1{a: 150}` as field 3 is `1a 03 08 96 01`; packed field 6 holding
   `[3, 270, 86942]` is `32 06 03 8e 02 9e a7 05`, where today's unpacked codec writes `30 03 30
   8e 02 30 9e a7 05`), and the round-trip and compatibility checks extended to nested messages.
8. **Compatibility linter.** Write `breaking_changes(old, new)` (removed fields without
   `reserved`, type changes, reused numbers). Success criteria: over the 36 writer × reader pairs
   of `V1, V2, V3, V3_REUSED, V1_NO_EMAIL, V1_PHONE_3`, your linter flags exactly the **8** pairs
   where `compatibility()` reports `corrupt` (each of v3′ and v1c against v1 and v2, both
   directions) and none of the 28 `ok` pairs as breaking; and it emits a *warning* for v1 → v1b
   ("removed without reserve"), which decodes fine today but is what made v1c's reuse possible.
9. **Cost-based rate limit.** Charge each GraphQL query `max_nodes(q) / 100` points from a budget
   of 5,000 per hour per client. Success criteria: the README query costs **4.2** points (420
   nodes), so ~**1,190** run per hour; `users(50){posts(20){comments(10)}}` costs **110.5** (45 per
   hour); the 46th is rejected with the remaining budget and reset time in the response.
10. **Design.** A one-page design doc (template in [`../principal/`](../principal/)) for the
    public API of a payouts product: resources, idempotency, pagination, webhooks, versioning and
    deprecation policy.
    Success criteria:
    - Every mutating endpoint states how it is idempotent (key, business key or naturally) and
      what a retry after the key TTL does, and the key store is sized with section 3's arithmetic
      (reference: 1,000 payout writes/s × 24 h TTL × 1 KB ≈ **86 GB**).
    - Lists paginate on an immutable, unique key with opaque tokens (reference: keyset reads 20
      rows per page at any depth, offset 19,020 at depth 19,000, check section 1); any "sorted by
      status change" view names its option (immutable key, snapshot, or dedupe-by-id sync).
    - Names the one-way doors (IDs, field numbers, error codes, webhook payload shape) and the
      two-way doors behind them.
    - A deprecation policy with a notice period, `Sunset`/`Deprecation` headers and a brownout
      plan.
    - Scores ≥ 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
11. **Design.** A webhook delivery platform for 50,000 endpoints and 100,000 events/s:
    per-endpoint queues, retries with jitter, auto-disable, replay, egress security; estimate the
    storage for 3 days of retries.
    Success criteria:
    - Retry storage = events/s × 259,200 s × failing fraction × event size, with the fraction
      stated: reference **~26 TB** if every event fails for 3 days at 1 KB each (100,000 × 259,200 ×
      1 KB), **~260 GB** with 1% of endpoints down; your number within 2× of the reference for your
      stated fraction.
    - One dead or slow endpoint cannot delay delivery to the others (per-endpoint queues and
      concurrency caps), and you say what that isolation costs.
    - States \$/month for the queue and storage tier with the arithmetic.
    - Names the blast radius of a bad deploy of the sender and the rollback plan (pause sends,
      replay from the event log).
    - SSRF defence: egress through a proxy that refuses private and metadata addresses.

## 20. Resources

- RFC 9110, *HTTP Semantics* (IETF, 2022): methods, safe/idempotent, conditional requests.
- RFC 9457, *Problem Details for HTTP APIs* (IETF, 2023); RFC 6585 (428, 429), RFC 8594
  (`Sunset`), RFC 9745 (`Deprecation`, 2025), RFC 7396 (JSON Merge Patch), RFC 6749 and
  RFC 7636 (OAuth 2.0, PKCE), RFC 7519 and RFC 8725 (JWT and its best current practices).
- IETF httpapi drafts: *The Idempotency-Key HTTP Header Field*; *RateLimit header fields*.
- Google, *API Improvement Proposals*, https://google.aip.dev (AIP-121 resource-oriented
  design, 136 custom methods, 151 long-running operations, 154 etags, 158 pagination,
  161 field masks, 180 backwards compatibility, 193 errors).
- Brandur Leach, *Designing robust and predictable APIs with idempotency* (Stripe, 2017) and
  *APIs as infrastructure: future-proofing Stripe with versioning* (Stripe, 2017).
- Malcolm Featonby, *Making retries safe with idempotent APIs* (Amazon Builders' Library).
- Marc Brooker, *Timeouts, retries, and backoff with jitter* (Amazon Builders' Library).
- *Evolving API Pagination at Slack* (Slack Engineering, 2017).
- Protocol Buffers documentation, *Encoding* and *Language Guide (proto3)*: varints, wire types,
  `reserved`, unknown fields. https://protobuf.dev
- GitHub Docs, *GraphQL API: rate and query limits* and *Validating webhook deliveries*.
- OWASP, *API Security Top 10* (2023).
- Pang et al., *Zanzibar: Google's Consistent, Global Authorization System* (USENIX ATC 2019):
  zookies as consistency tokens.
- Titus Winters, Tom Manshreck, Hyrum Wright, *Software Engineering at Google* (O'Reilly, 2020):
  Hyrum's law and deprecation.
- Markus Winand, *Use The Index, Luke*: "We need tool support for keyset pagination".
