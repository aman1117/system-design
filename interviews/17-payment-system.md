# Design a payment system (Stripe-like)

> **Asked at:** payment companies (Stripe, Adyen, PayPal, Block), marketplaces (Uber, Airbnb, DoorDash), e-commerce (Amazon, Shopify), fintechs · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`api_design`](../api_design/) (idempotency, webhooks), [`databases`](../databases/) (transactions, lost updates), [`architecture`](../architecture/) (sagas, event sourcing), [`messaging`](../messaging/) (outbox, inbox), [`reliability`](../reliability/) (timeouts, retries, breakers), [`partitioning`](../partitioning/), [`principal`](../principal/) (decision matrix)
> **Prerequisite reading:** [`api_design/idempotency.hpp`](../api_design/idempotency.hpp) and [`api_design/webhooks.hpp`](../api_design/webhooks.hpp), [`architecture/saga.hpp`](../architecture/saga.hpp), [`messaging/outbox.hpp`](../messaging/outbox.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Scale is easy here and correctness is everything. The write rate fits on a few relational
primaries; candidates fail on a double charge after a timeout, a balance updated in place, or no
answer to "how do you know the money arrived?". Design the chain of idempotency keys, the
double-entry ledger and reconciliation as one system.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify flows (pay-in, refund, payout), are we the PSP or calling PSPs | Money flows before boxes |
| 5–10 | Estimates: writes/s and money at stake per 0.01% error | Throughput is small, errors are expensive |
| 10–15 | API with idempotency keys, integer minor units, webhooks | Idempotency in the contract |
| 15–20 | Payment state machine, attempts, double-entry ledger, outbox | Append-only, balanced, unique references |
| 20–30 | High-level design + confirm path with a PSP timeout | Unknown outcomes as a state |
| 30–45 | Deep dives: idempotency chain, ledger, PSP integration, reconciliation | Options, numbers, a choice |
| 45–60 | Failures, scaling, security, evolution | RPO = 0, blast radius, PCI, sequencing |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Are we a PSP or a platform calling PSPs? | This design is a Stripe-like platform: a merchant API in front of several downstream processors (PSPs/acquirers) it must reconcile against |
| Pay-in only, or refunds, payouts, disputes? | Money leaving you needs holds, reserves and its own idempotency |
| Cards only, or bank transfers? | Bank rails fail late (returns days later): states must allow late failure |
| Separate authorize and capture? | Adds the authorized-but-uncaptured `requires_capture` state, which expires (~7 days for online cards) into `canceled` |
| Multi-currency, data residency? | Per-currency accounts, FX journals; EU data in the EU |

**Functional:** create/confirm/capture/cancel payments (automatic or manual capture); full and
partial refunds; disputes (chargebacks) as a payment state with ledger journals; every money movement in
an append-only **double-entry ledger**; signed webhooks to merchants and from PSPs; scheduled
payouts to sellers; **reconciliation** against PSP settlement reports and bank statements.

**Non-functional:**

| Property | Target |
|---|---|
| Correctness | No double charge, no lost payment, every journal balances (money conserved) |
| Durability | RPO = 0 for acknowledged payments and postings |
| Availability | 99.99% for create/confirm (about 4.3 min/month) |
| Latency | p99 < 300 ms of *our* overhead; end-to-end dominated by the PSP (assume hundreds of ms typical, seconds in the tail) |
| Consistency | Linearizable per payment; read-your-writes in the API; reporting may lag |
| Retention | Financial records for years (assume 7; varies by jurisdiction) |

**Reading the targets:** p99 < 300 ms means that 99 of every 100 requests need less than 300 ms of
our own time.

**Out of scope:** card network internals, the fraud model itself, KYC, tax, dashboards.

## 2. Back-of-the-envelope estimates

**Assumptions.** 50 M successful payments/day. Sanity check: Stripe reported about \$1 trillion of
payment volume for 2023; at a \$60 average that is $10^{12} / 60 / 365 \approx 46$ M/day. 1.3
attempts per success; peak = 3x (peak hour) x 2 (Black Friday) = **6x average**.

| Quantity | Computation | Result |
|---|---|---|
| Payments/s | 50,000,000 / 86,400 s = 579/s; x 6 | **579 avg, 3,470 peak** |
| PSP calls/s, peak | 579 x 1.3 x 6 | **4,520/s** |
| API requests/s, peak | 6 calls per payment: 300 M/day / 86,400 = 3,472/s; x 6 | **20,800/s** |
| Mutating requests | 3 per payment: 150 M/day / 86,400 = 1,736/s; x 6 | **10,400/s peak** |
| Ledger journals | 3 per payment (capture, settlement/fee, payout): 150 M/day | **1,736/s avg, 10,400/s peak** |
| Ledger entries | 450 M/day x 250 B (row + indexes) | **112 GB/day, 41 TB/year** |
| Payment rows | 50 M x 2 KB | **100 GB/day, 36.5 TB/year** |
| Idempotency keys live | 150 M/day x 24 h TTL x 1 KB | **150 GB** (19 GB per shard at 8 shards) |
| Merchant webhook events | 4 per payment = 200 M/day x 2 KB | **2,315/s avg, 400 GB/day** |
| Money moved | 50 M x \$60 | **\$3 B/day, about \$1.1 T/year** |
| 7-year retention | (41 + 36.5) TB x 7 | **about 540 TB** before replicas |

**Machines.** API: 20,800 / ~1,000 req/s per 4-vCPU instance (I/O-bound; replace with a load test) =
21; times 1.5 for headroom = 32; plus 2 spares in each of the 3 zones (N+2) = **38**. Databases:
budget ~1,500–2,500 write transactions/s per relational primary at < 50% CPU (assumption): 10,400 /
2,000 ≈ 5.2, so **8 shards** each for payments and ledger, each with a synchronous standby.

**So what.**
1. **About 10k writes/s fits sharded Postgres/MySQL.** Choose the store for multi-row ACID, not
   throughput. [`principal/tradeoff_matrix.hpp`](../principal/tradeoff_matrix.hpp) scores this exact
   decision: Postgres 4.11, Spanner-style NewSQL 3.68, DynamoDB-style 3.32; it flips to NewSQL only
   if five-year scale is weighted above 5.67 (vs 3), multi-region above 4.67 (vs 2), team
   familiarity below 1.33 (vs 4) or cost below 0.33 (vs 3). Where 5.67 comes from: a score is the
   sum of weight × points, divided by the sum of the weights. Without the scale row Postgres leads
   by 72 − 55 = 17. On scale NewSQL has 5 points and Postgres 2, so each unit of weight wins back 3,
   and 17/3 = 5.67.
2. **Errors cost more than servers.** At \$3 B/day, a 0.01% duplicate rate is 5,000 double charges,
   about \$300k a day. Every mechanism below exists to make that zero.
3. **Latency belongs to the PSP.** Outcomes must be allowed to resolve asynchronously
   (`processing`, then webhook).
4. **Retention dominates storage:** monthly ledger partitions, old ones tiered to cheap storage.
5. **Idempotency keys live with the payment rows** (same shard, same transaction), expired by
   dropping daily partitions.

## 3. API design

REST over HTTPS, secret API keys server-side. Amounts are **integers in minor units** with an ISO
4217 currency. Every mutating call takes an `Idempotency-Key`.

```http
POST /v1/payment_intents
Authorization: Bearer sk_live_...
Idempotency-Key: 6f1c2a9e-4b7d-4f61-9a55-0f3e2d1c8b7a

{"amount": 4999, "currency": "usd", "customer": "cus_81", "payment_method": "pm_tok_4242",
 "capture_method": "automatic", "transfer": {"destination": "acct_seller_42", "amount": 4499},
 "metadata": {"order_id": "ord_9001"}}
```

```json
{"id": "pi_01HZX3K7Q2", "object": "payment_intent", "amount": 4999, "currency": "usd",
 "status": "requires_confirmation", "created": 1763469128}
```

`POST /v1/payment_intents/{id}/confirm` returns `succeeded`, `requires_capture` (authorized, when
`capture_method` is `"manual"`), `requires_action` (3-D Secure),
**`processing` with 202 (outcome not yet known)**, or 402 with a decline code. Also
`.../capture` (optional `amount_to_capture`; only from `requires_capture`), `.../cancel` (void an
uncaptured authorization; 409 after capture, use a refund), `POST /v1/refunds`, `GET /v1/payment_intents/{id}`
(primary or LSN token for read-your-writes) and `GET /v1/balance_transactions?limit=100&starting_after=...`
(keyset cursor, [`api_design/pagination.hpp`](../api_design/pagination.hpp)).

**Internal ledger RPC**, idempotent on `journal_id`:

```protobuf
message PostJournalRequest {
  string journal_id = 1;      // deterministic, e.g. "att_7:capture"; primary key in the ledger
  string type = 2;            // capture | refund | fee | payout | dispute | dispute_reversal | reversal
  int64 effective_at_ms = 3;
  repeated Entry entries = 4; // must balance per currency
}
message Entry {
  string account_id = 1;      // "psp_clearing:adyen:usd", "seller_payable:acct_42:usd"
  bool debit = 2;
  int64 amount_minor = 3;     // > 0
  string currency = 4;
}
```

**Merchant webhooks** are signed like [`api_design/webhooks.hpp`](../api_design/webhooks.hpp)
(`Signature: t=...,v1=HMAC-SHA256(t.body)`), retried with capped backoff and jitter for up to
3 days, each with a stable event `id`.

| Code | Meaning | Client action |
|---|---|---|
| 400 | Invalid (rejected before the key is recorded) | Fix, retry with same key |
| 402 | Declined | Ask the customer; no automatic retry |
| 409 / 422 | Key in flight / same key, different body | Back off / client bug |
| 429 | Per-merchant token bucket ([`reliability`](../reliability/)) | Honor `Retry-After` |
| 5xx, timeout | **Outcome unknown** | Retry with the **same** key, never a new one |

## 4. Data model and storage choice

**Payments DB**: sharded relational, shard key `merchant_id`; IDs embed the shard (Instagram-style,
[`partitioning`](../partitioning/)) so `pi_...` routes without a lookup.

```sql
CREATE TABLE payment_intents (
  id text PRIMARY KEY, merchant_id text NOT NULL, currency char(3) NOT NULL,
  amount bigint NOT NULL CHECK (amount > 0),
  amount_captured bigint NOT NULL DEFAULT 0,
  amount_refunded bigint NOT NULL DEFAULT 0 CHECK (amount_refunded <= amount_captured),
  status text NOT NULL, version int NOT NULL, created_at timestamptz NOT NULL);
CREATE TABLE payment_attempts (            -- one row per call to a PSP
  id text PRIMARY KEY,                     -- att_7: also the idempotency key sent to the PSP
  intent_id text NOT NULL, psp text NOT NULL, psp_reference text UNIQUE,
  state text NOT NULL,                     -- pending | unknown | authorized | succeeded | failed | voided
  created_at timestamptz NOT NULL);
CREATE TABLE idempotency_keys (
  merchant_id text, key text, fingerprint bytea NOT NULL, state text NOT NULL,
  recovery_point text NOT NULL,            -- started | attempt_created | psp_called | finished
  response_code int, response_body jsonb, locked_at timestamptz, created_at timestamptz,
  PRIMARY KEY (merchant_id, key));
CREATE TABLE outbox (id bigserial PRIMARY KEY, aggregate_id text, type text, payload jsonb);
```

**Ledger DB**: sharded by `account_id`, `entries` partitioned by month, append-only (no
`UPDATE`/`DELETE` grants):

```sql
CREATE TABLE journal (journal_id text PRIMARY KEY, type text, effective_at timestamptz);
CREATE TABLE entries (journal_id text, account_id text, direction char(1),
  amount_minor bigint CHECK (amount_minor > 0), currency char(3), created_at timestamptz);
CREATE TABLE balances (account_id text PRIMARY KEY, balance_minor bigint,
  allow_negative boolean, version bigint);
```

Invariant: in every journal, per currency, $\sum \text{debits} = \sum \text{credits}$. Count a debit
as + and a credit as −: every journal then adds up to 0, so the whole ledger sums to zero.

**A marketplace payment in double entry.** Buyer pays \$100.00; platform keeps 10%; the PSP
charges \$3.20 and settles \$96.80 two days later; the seller is paid \$90.00.

| Journal | Debit | Credit | Amount |
|---|---|---|---|
| capture | PSP clearing (asset) | Seller payable (liability) | \$90.00 |
| capture | PSP clearing | Commission revenue | \$10.00 |
| settlement | Bank cash | PSP clearing | \$96.80 |
| settlement | Processing fees (expense) | PSP clearing | \$3.20 |
| payout | Seller payable | Bank cash | \$90.00 |

PSP clearing nets to exactly zero (100.00 − 96.80 − 3.20). That is the reconciliation signal: a
clearing account that is not zero after its settlement window is a break with an exact amount.

| Access pattern | Key | Rate | Note |
|---|---|---|---|
| Get payment | `payment_intents.id` | ~10k/s peak | primary for read-your-writes |
| Idempotency insert-if-absent | `(merchant_id, key)` | every mutation | same transaction as the effect |
| Stuck attempts | index `(state, created_at)` | every few s | recovery workers |
| PSP webhook → attempt | `psp_reference` / attempt id | ~4.5k/s peak | inbox dedupe on PSP event id |
| Post journal | `journal.journal_id` | ~10k/s peak | duplicate = replay |
| Statement | `entries (account_id, created_at)` | reports | keyset pagination |
| Reconciliation | entries by day ⨝ settlement lines by reference | daily, hourly | batch on a replica or warehouse copy |

**Why relational:** a posting writes 3–6 rows that commit together under a unique constraint and a
guarded balance update: a single-shard ACID transaction. KV stores push transactions into your
code; NewSQL buys cross-shard transactions you do not need yet.

## 5. High-level design

```mermaid
flowchart LR
    M["Merchant server or SDK"] --> GW["API gateway<br/>auth, rate limits"]
    GW --> API["Payment API<br/>stateless"]
    API --> VAULT["Card vault<br/>PCI zone, tokens"]
    API --> RISK["Risk scoring"]
    API --> PDB[("Payments DB<br/>intents, attempts,<br/>idempotency keys, outbox")]
    API --> ROUTER["PSP router<br/>circuit breakers"]
    ROUTER --> PSPA["PSP or acquirer A"]
    ROUTER --> PSPB["PSP or acquirer B"]
    PSPA -.->|"signed webhooks"| WIN["Webhook ingress<br/>verify, inbox"]
    WIN --> PDB
    PDB -->|"CDC of outbox"| BUS["Event log<br/>Kafka-like"]
    BUS --> REC["Recovery workers<br/>unknown outcomes"]
    REC --> ROUTER
    BUS --> LEDGER["Ledger service"]
    LEDGER --> LDB[("Ledger DB<br/>journal, entries, balances")]
    BUS --> WHOUT["Webhook dispatcher"]
    WHOUT -.-> M
    FILES["PSP settlement files<br/>bank statements"] --> RECON["Reconciliation jobs"]
    LDB --> RECON
    RECON --> BREAKS["Break queue<br/>auto-fix, then ops"]
    LEDGER --> PAYOUT["Payout saga"]
    PAYOUT --> BANK["Bank rails"]
```

- **Payment API** runs the idempotency state machine, creates attempts, calls the PSP router with a
  deadline, and writes every state change plus an **outbox** row in one transaction.
- **Card vault** is the only component that sees card numbers. **PSP router** picks a processor
  (currency, cost, health) behind one circuit breaker per PSP
  ([`reliability/resilience.hpp`](../reliability/resilience.hpp)).
- **Webhook ingress** verifies, dedupes in an inbox, then **re-reads status from the PSP** before
  transitioning. **Recovery workers** resolve `unknown` attempts by querying the PSP.
- **Ledger service** posts balanced journals idempotently and owns balances. **Reconciliation**
  matches the ledger with settlement files and bank statements. **Payout saga** moves seller
  balances out after a reserve window.

**Payment state machine.** Transitions follow only these edges, each a guarded `UPDATE ... WHERE
status = :expected AND version = :v`, so a late or duplicate webhook that names a transition the
current state does not have is dropped (and the status re-read from the PSP). The status values
match the API: `requires_capture` is the authorized-but-uncaptured state of `capture_method:
"manual"`, `canceled` is terminal, and the only edge back into `succeeded` is a dispute won.

```mermaid
stateDiagram-v2
    [*] --> requires_confirmation
    requires_confirmation --> processing: confirm
    requires_confirmation --> canceled: cancel
    processing --> requires_action: 3DS challenge
    requires_action --> processing: 3DS done
    processing --> succeeded: authorized and captured
    processing --> requires_capture: authorized, manual capture
    processing --> requires_payment_method: declined
    processing --> unknown_outcome: PSP timeout or 5xx
    unknown_outcome --> succeeded: status query or webhook
    unknown_outcome --> requires_capture: query shows auth only
    unknown_outcome --> requires_payment_method: PSP confirms no charge
    requires_payment_method --> processing: new attempt, new PSP key
    requires_payment_method --> canceled: cancel
    requires_capture --> succeeded: capture, full or partial
    requires_capture --> canceled: void, or authorization expired
    succeeded --> refunded: refunds reach captured amount
    succeeded --> disputed: chargeback opened
    disputed --> succeeded: dispute won
    disputed --> dispute_lost: dispute lost
```

- **`requires_capture`** holds the customer's funds without moving them (hotels, marketplaces that
  ship later). `capture` may take less than the authorized amount (`amount_to_capture`); the
  remainder is released. Authorizations expire: for online card payments typically after about 7
  days (network- and transaction-type-dependent; shorter for some merchant-initiated and in-person
  payments), so a scheduler warns the merchant before expiry and the PSP's expiry event moves the
  intent to `canceled`.
- **`canceled`** is reached by `POST .../cancel` before capture (for an authorization this is a
  **void**: the hold is released, no money moved, no ledger journal) or by authorization expiry.
  After capture there is no cancel, only refunds.
- **`disputed`** is entered on the PSP's chargeback notification, which arrives days to months after
  capture with the amount already debited plus a fee: the ledger posts a `dispute` journal at once
  (section 14, follow-up 8). Winning posts a `dispute_reversal` journal and returns to `succeeded`;
  losing is terminal. Partial refunds stay in `succeeded` (`amount_refunded` tracks them).

**Critical path: confirm, the PSP times out, a webhook resolves it.**

```mermaid
sequenceDiagram
    participant C as Merchant
    participant A as Payment API
    participant D as Payments DB
    participant P as PSP
    participant W as Webhook ingress
    participant L as Ledger
    C->>A: POST confirm pi_1, Idempotency-Key k1
    A->>D: txn insert k1 in_flight, attempt att_7 pending, outbox
    A->>P: authorize and capture, PSP idempotency key att_7
    Note over A,P: 8 s deadline passes, outcome unknown
    A->>D: txn att_7 unknown, k1 done with 202 processing
    A-->>C: 202 processing
    P-)W: webhook charge.succeeded for att_7
    W->>W: verify HMAC, inbox dedupe on event id
    W->>P: GET charge by key att_7
    P-->>W: captured 4999 usd
    W->>D: txn att_7 succeeded, intent succeeded, outbox
    D-)L: CDC delivers payment.captured
    L->>L: post journal att_7 capture, duplicate id is a no-op
    L-)C: dispatcher sends payment_intent.succeeded
```

A retry with `k1` replays the stored 202; the merchant reads the intent or waits for the webhook.
Nothing ever calls the PSP for this payment with a new key until a definitive decline.

## 6. Deep dives

### 6.1 Idempotency end to end: one key per hop

An edge `Idempotency-Key` protects one hop; money is duplicated at *any* hop that retries. In
[`api_design/idempotency.hpp`](../api_design/idempotency.hpp), 5% crashes after the charge
double-charged **101 of 2,000** customers when the key was not passed to the processor, **0**
when it was; check-then-act key storage double-charged in **114 of 150** races.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| No keys | Retry blindly | Simple | An answer is lost with chance $p$: a second charge. Two are lost with chance $p^2$: a third. On average $1 + p + p^2 + \cdots = 1/(1-p)$ charges, 1.25 at 20% loss | Never |
| Edge key only | Key stored at the API | Fixes client retries | A crash after the PSP call re-runs the charge | Internal-only effects |
| **Derived key per hop** | Edge key → attempt id → PSP key; journal id = attempt id + type; inbox tables | Each hop dedupes with a local unique constraint | More tables; keys must be deterministic | **Default** |
| 2PC across hops | Prepare/commit | Atomic | PSPs and banks don't participate; blocks ([`consensus/two_pc.hpp`](../consensus/two_pc.hpp)) | One database only |

**The chain.** (1) Merchant → API: atomic `INSERT ... ON CONFLICT DO NOTHING` of
`(merchant_id, key)` in the same transaction as the attempt; fingerprint → 422; in flight → 409;
stored response replayed; 24 h TTL. (2) **Atomic phases** (Brandur Leach's Postgres design):
commit `key + attempt(pending)`, call the PSP **outside** any transaction, commit the result; a
crash resumes from `recovery_point`. (3) API → PSP: the attempt id is the PSP key; a new attempt
id only after a *definitive* decline. (4) PSP → us: inbox on the PSP event id. (5) Bus → ledger:
`journal_id` is a primary key, so redelivery inserts nothing (the `InboxConsumer` of
[`messaging/outbox.hpp`](../messaging/outbox.hpp); without it, 28 wrong effects in 175 orders).
(6) Us → merchant: stable event ids; receivers dedupe and drop stale versions (`SafeReceiver`).

**Choice:** derived keys, because at-least-once delivery plus an idempotent effect at every hop
composes into exactly-once effects with no global coordination. The weakest hop sets the
guarantee; a PSP without keys is handled in 6.3.

### 6.2 The double-entry ledger and hot accounts

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Mutable balance | `UPDATE accounts SET balance` | Trivial | No history; lost updates under READ COMMITTED (Flexcoin) | Never |
| Single-entry log | Signed amounts per account | History | Nothing forces the other side; money from nowhere | Toys |
| **Journal + materialized balances** | Balanced journals, balances updated in the same transaction | Invariant checkable; audit trail; fast reads | Hot rows; corrections are new entries | **Default** |
| Event-sourced ledger | Journals are events, balances projections ([`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp)) | Rebuildable read models | Aggregate loading, more machinery | Many read models |

Each posting is one single-shard transaction: insert the journal (unique id), insert entries,
check sums, then update balances with a guard:

```sql
UPDATE balances SET balance_minor = balance_minor - :amt, version = version + 1
 WHERE account_id = :acct AND (allow_negative OR balance_minor >= :amt);
-- 0 rows => insufficient funds => roll back the whole journal
```

One atomic conditional statement closes the read-check-write race that cost Flexcoin its coins;
the [`databases`](../databases/) contention simulation loses 15.8% of increments at 20 hot rows
with READ COMMITTED read-then-write.

**Hot accounts.** Every capture credits `commission_revenue:usd`: 3,470 updates/s on one row at
peak. A row lock lives until commit (WAL flush included), so at ~1–2 ms per transaction a row
sustains roughly 500–1,000 updates/s. Fixes: split into $k$ sub-accounts chosen by hash of the
journal id ($k = 16$ → 217/s per row); or keep **no materialized balance** for accounts without a
constraint (revenue, fees) and compute them in reporting; or batch per 50–100 ms. Materialize and
guard only accounts with an invariant (seller payables, wallets).

**Corrections are reversing journals**, never edits. **Keep journals single-shard by construction:**
a capture touches a seller account (on the merchant's shard) *and* system accounts (PSP clearing,
commission revenue) that every merchant shares; if those lived once, almost every journal would be
cross-shard. So system accounts exist **once per ledger shard** (`psp_clearing:adyen:usd:s07`),
which is the same split that cures the hot row; reporting and reconciliation sum the shard
sub-accounts. Genuinely **cross-shard journals** (a transfer between two merchants on different
shards) go through per-shard **suspense accounts** in an idempotent saga; suspense must net to
zero, so a half-done transfer is a visible break. Co-locate a merchant's accounts so most journals
stay single-shard.

### 6.3 PSP integration: timeouts, webhooks, routing

A timeout means the charge **may** have happened.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Retry, new key | New request | Simple | Double charge | Never |
| Retry, **same** key | PSP dedupes | Resolves most timeouts in seconds | Needs PSP support | Most modern PSPs |
| Query status by our reference | `GET` by key or merchant reference | No new charge risk | Eventual indexing | Recovery workers: 5 s, 1 min, 10 min... |
| Wait for webhook | PSP pushes the result | No polling | Late, duplicated, out of order, may never arrive | Combined with querying |
| Fail over to PSP B | Route the retry elsewhere | Availability | **Double charge** if A silently succeeded | Only after a definitive decline or a void |
| Reconcile later | Settlement file is truth | Catches all | Hours to a day | Always, as backstop |

**Choice:** same-key retry within the deadline, then `unknown` + 202; recovery workers query with
backoff and full jitter; webhooks are **hints** that trigger a re-read; reconciliation is the
backstop. (Full jitter: before retry $k$ = 0, 1, 2, ..., wait a random time between 0 and the
smaller of a cap and $\text{base} \times 2^k$.) Route to PSP B only *before* sending to A (A's
breaker open) or after a definitive decline, so a payment never has two possibly-successful
attempts. If a PSP has no keys: record the attempt first, pass our reference as its order id, and
query before any retry; if it has no query API, don't retry at all and let reconciliation adopt or
refund.

**Ingress rules** ([`api_design/webhooks.hpp`](../api_design/webhooks.hpp)): HMAC over the raw body,
constant-time compare, 300 s timestamp tolerance; durable inbox insert, then 200 within seconds;
forward-only transitions; "succeeded" for an attempt you marked failed is a break, not an overwrite.
Deadlines come from the PSP's p99.9 latency; a 10% per-PSP `RetryBudget` stops a brownout from
becoming a retry storm: each request earns 0.1 of a retry, so retries add at most 10% load. Without
it, 3 retries after every failure make 4x load when every call fails.

### 6.4 Reconciliation: proving the money moved

Idempotency prevents the duplicates you can foresee; reconciliation finds the rest: a PSP charge
with no record, a capture never settled, a wrong fee, a deposit that never arrived.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| None | Trust the code | Free | Customers and auditors find errors | Never |
| **Daily three-way match** | Ledger ⨝ PSP settlement file ⨝ bank statement on reference, amount, currency, fee | Complete; matches T+1 PSP reports | A day late | **Baseline** |
| Near-real-time match | PSP events vs journals as they arrive | Breaks in minutes | Intraday data incomplete | High-value flows, on top of daily |

The match is a join: 50 M lines/day x 300 B = 15 GB, a reduce-side join
([`stream_processing/mapreduce.hpp`](../stream_processing/mapreduce.hpp)) of minutes. Break classes:
**in PSP, not in ledger** (unresolved unknown) → adopt if the intent exists, else refund;
**in ledger, not in PSP** → wait for the window, then re-capture or reverse; **amount/fee
mismatch** → adjustment journal to a variance account, alert above a threshold; **clearing not
zero after window** → aging dashboard per PSP and currency.

**Automation is mandatory.** At an assumed 0.05% break rate: 50 M x 0.0005 = 25,000 breaks/day; at 2
minutes each, 833 hours/day, which is 833 / 8 ≈ 104 people. Auto-resolve > 99% of known classes; the
residue goes to an owned queue with SLAs.

### 6.5 Exactly-once money movement across services

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Dual write | Save, then publish | Easy | 23 of 200 events lost at 10% crashes ([`messaging/outbox.hpp`](../messaging/outbox.hpp)) | Never |
| **Outbox + idempotent consumers** | State + outbox row in one transaction; CDC; inbox | 0 wrong effects in the module | Duplicates to absorb, lag | **Every state change** |
| **Orchestrated saga** | Durable log, idempotent steps, compensations ([`architecture/saga.hpp`](../architecture/saga.hpp)) | Resumable; money conserved over 1,000 fault-injected sagas | Compensations are business logic | **Multi-step flows** |
| Kafka transactions | Atomic read-process-write ([`messaging/transactions.hpp`](../messaging/transactions.hpp)) | Exactly-once inside Kafka | External effects still at-least-once | Internal stream jobs |

**Choice:** outbox everywhere plus an orchestrated saga for marketplace orders and payouts, ordered
for the pessimistic view: risk check and authorization hold (compensatable: void) **before** the
**capture pivot**; seller credit and payout scheduling (retriable) after it. Payouts wait a reserve
window so refunds and chargebacks come out of the seller's balance, not the platform's cash.

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| Today | Hot platform accounts | Split or unmaterialized system accounts |
| **10x** (35k payments/s, 104k journals/s) | 8 shards; one CDC pipeline; daily recon window | 64 shards by moving merchant ranges with CDC backfill + verify ([`architecture/migration.hpp`](../architecture/migration.hpp)); partitioned event log; recon parallel per PSP and day |
| 10x | Whale merchants | Dedicated cells, per-merchant limits; a merchant above one primary's write capacity is sub-sharded by `hash(merchant_id, idempotency_key)`, and the intent id embeds that sub-shard so retries and reads land on the same primary |
| **100x** | Cross-shard journals common | Re-run the decision matrix: NewSQL when scale/multi-region dominate, or sagas over suspense accounts |
| Multi-region | Region loss, residency | **Home region per merchant**; active-active across merchants, never for one payment; synchronous cross-zone replication for RPO = 0 |

Two regions confirming the same intent is a double charge. Cross-region replication is async, so a
regional DR failover reconciles the last seconds against PSPs before taking writes (RTO minutes).

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| PSP timeout | Deadline | `unknown`, same-key retry, query, webhook, recon | `processing` briefly; no double charge |
| PSP brownout | Error rate, breaker | New payments to PSP B; `unknown` ones stay on A | Some lower auth rate |
| Duplicate/out-of-order webhooks | Inbox hit, illegal transition | Drop, re-read status | None |
| API crash mid-request | Key `in_flight` past lock timeout | Resume from recovery point; PSP dedupes | 409 then real result |
| DB primary loss | Health check | Fail over to **synchronous** standby (async failover loses acked writes: [`replication/leader_follower.hpp`](../replication/leader_follower.hpp)) | Seconds of errors |
| Event bus down | Producer errors | Outbox accumulates; CDC catches up | Ledger, webhooks late |
| Ledger bug | Invariant checks | Stop poster, reversing journals, replay | Delayed balances, payouts |
| Settlement file late | Expected-file SLA | Hold the close, re-fetch | Payouts may slip a day |
| Bad deploy | Decline/error anomaly per cell | Cell-by-cell rollout ([`architecture/cells.hpp`](../architecture/cells.hpp)) | One cell |

## 9. Security, privacy and abuse

- **PCI DSS scope reduction:** card data only in the vault (tokenization, HSM-held keys); SDKs post
  card data straight to the vault; everything else handles tokens.
- **Auth:** restricted API keys, mTLS to PSPs and banks, signed webhooks both ways with dual-secret rotation.
- **Strong customer authentication** (3-D Secure) where PSD2 or risk requires it.
- **Card testing:** many small authorizations with stolen cards; rate limit per merchant, IP,
  device and BIN; score risk before calling the PSP.
- **Race attacks** on refunds/payouts: `CHECK (amount_refunded <= amount_captured)` and guarded
  updates make the database the referee (ACIDRain, [`databases`](../databases/)).
- **Insiders:** manual adjustments are journals with reason codes and two-person approval.
- **Privacy vs retention:** keep PII out of the ledger, reference a deletable store or crypto-shred
  (`KeyVault` in [`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp)).

## 10. Observability and SLOs

| SLI | SLO | Alert |
|---|---|---|
| Confirm availability (non-5xx, declines excluded) | 99.99% / 30 d | Burn rate (error rate ÷ allowed error rate) 14.4x/1 h, 6x/6 h ([`observability`](../observability/)) |
| Added latency p99 (PSP time excluded) | < 300 ms | 5-min p99 breach |
| Authorization rate per PSP, brand, country | Within 2 points of 7-day baseline | Anomaly: a PSP silently declining is an outage that returns 200 |
| `unknown` attempts older than 10 min | 0 | Any for 15 min |
| `requires_capture` intents within 24 h of authorization expiry | Merchant-notified, 100% | Rising count: a merchant's capture job is broken and its revenue is about to be released by expiry |
| Outbox age | < 5 s p99 | > 60 s |
| Sum of all balances per currency | Exactly 0 | Page on any non-zero |
| Clearing accounts past window | 0 unexplained | Aging > 3 days |
| T+1 auto-match rate | > 99.9% | Below, or file missing |

## 11. Cost

Approximate on-demand list prices; use them for ratios.

| Item | Arithmetic | Monthly |
|---|---|---|
| Compute | 60 instances (38 API, 22 for PSP router, ledger, webhooks and workers) x ~\$0.20/h x 730 h | ~\$8.8k |
| Payments DB | 8 shards x 3 instances x ~\$2/h x 730 h | ~\$35k |
| Ledger DB | same | ~\$35k |
| Hot storage | 90 d x 212 GB/day = 19 TB x 3 copies x ~\$0.10/GB | ~\$5.7k |
| Archive (year 7) | 540 TB x ~\$0.004/GB | ~\$2.2k |
| Event log + CDC | 10 nodes x ~\$0.70/h x 730 h | ~\$5k |
| **Total** | | **~\$90–100k** |

Against \$90 B/month of volume, infrastructure is about 0.0001%. Card processing costs
(interchange, scheme fees, PSP margin) are commonly a couple of percent in the US: on the order of
\$2 B/month here. **The lever is not servers**: one point of authorization rate is \$900 M/month of
volume; smart routing, network tokens and soft-decline retries matter more. On infrastructure,
reserved database instances and archiving old partitions are the levers.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | API, DB, a PSP call | Pay-in, refunds, payouts, webhooks both ways; "no double charge" as a requirement | Money-movement invariants (conservation, RPO = 0, audit); who owns the chart of accounts |
| Data & storage | Status and balance columns | Double-entry journal, unique journal ids, guarded balances, outbox | Append-only ledger with reversals and suspense accounts; store chosen by a matrix with flip points |
| Scaling | Replicas, caches | Shard by merchant/account; hot-account splits | Home-region cells; when and how to move to NewSQL (CDC backfill + verify) |
| Failure handling | Key at the API | Keys per hop, `unknown` state, webhooks as hints, sagas | Reconciliation as the real exactly-once; break taxonomy with auto-resolution and SLAs |
| Cost / operability | Server count | Monthly bill; DB dominates | Infra ~0.0001% of volume; auth rate and fees are the levers; break-queue staffing math |
| Evolution | Grow the monolith | Separate ledger service | Sequence: idempotency + ledger, then multi-PSP routing, then real-time recon; migration off a mutable balance table |

**Principal-only insights.**
1. **Exactly-once is idempotency plus reconciliation.** Keys stop the duplicates you predict;
   reconciliation finds the ones you didn't. A design without reconciliation is unfinished.
2. **Unknown is a state with an owner.** Modeling `unknown_outcome` with timers and aging dashboards
   is what lets you neither double-charge nor drop a sale.
3. **The capture pivot shapes the saga.** Everything risky goes before it; everything after must be
   retriable; payout delay is a credit-risk decision expressed as a timer.
4. **At 10k writes/s, spend complexity on invariants, not on the database.** Sharded SQL plus
   rigorous ledger tooling beats a distributed store you don't need yet.
5. **The ledger is an organizational contract** read by finance, risk and engineering; posting
   rules and corrections need change control like a public API.

## 13. Common mistakes and red flags

- Floats for money; amounts without currency.
- Retrying a timed-out PSP call with a new key, or failing over to another PSP after a timeout.
- Holding a DB transaction open across the PSP call.
- A mutable balance column; editing or deleting ledger rows.
- `SELECT` then `INSERT` idempotency instead of an atomic insert.
- Save-then-publish dual writes; trusting webhooks as ordered, unique or authoritative.
- "2PC with the PSP"; no reconciliation, or a reconciliation report nobody owns.
- Card numbers outside a vault; active-active writes for the same payment.

## 14. Follow-up questions

1. The merchant's confirm call times out. How do they learn whether the customer was charged?
   <details><summary>Answer</summary>

   Retry with the **same** `Idempotency-Key`: a finished request replays its stored response
   (possibly 202 `processing`), an in-flight one returns 409. They can also `GET` the intent and
   will receive the webhook. Never a new key for the same logical payment.

   </details>
2. The PSP timed out and supports no idempotency keys. What now?
   <details><summary>Answer</summary>

   The attempt was recorded first with our reference sent as the PSP's order id. Mark it
   `unknown`, query by that reference before any retry; with no query API, don't retry: wait for
   the webhook or settlement file and let reconciliation adopt or refund. You may lose a sale;
   you never double charge.

   </details>
3. Two concurrent refunds together exceed the captured amount. How is that prevented?
   <details><summary>Answer</summary>

   A guarded update, `... SET amount_refunded = amount_refunded + :r WHERE id = :id AND amount_refunded + :r <= amount_captured`,
   plus the `CHECK` constraint. One wins, the other updates 0 rows and fails. Idempotency keys
   don't help: these are two different operations.

   </details>
4. The platform revenue account is a hot row. Fix it without losing correctness.
   <details><summary>Answer</summary>

   It has no constraint, so it needs no locked balance: compute it from entries, or split into
   16 sub-accounts by hash of journal id (3,470/s becomes 217/s per row). Keep guarded,
   materialized balances only for accounts with invariants.

   </details>
5. Migrate from a legacy `balance` column to the ledger with zero downtime.
   <details><summary>Answer</summary>

   Opening-balance journals at a known LSN, CDC from that LSN posted as journals, continuous
   verification that ledger balances equal legacy balances, shadow reads, then flip writes per
   merchant cohort with reverse CDC for rollback ([`architecture/migration.hpp`](../architecture/migration.hpp)).
   No application dual writes.

   </details>
6. How do you know, continuously, that the ledger is right?
   <details><summary>Answer</summary>

   Independent jobs check: every journal balances per currency, the global sum is zero, the
   balances table equals the sum of entries (sampled continuously, full daily), clearing and
   suspense accounts return to zero, and the three-way match. A violation pages and pauses payouts.

   </details>
7. Why not Kafka exactly-once for the whole flow?
   <details><summary>Answer</summary>

   Kafka transactions are atomic only inside Kafka. A PSP charge, bank transfer or DB write in the
   loop remains at-least-once ([`messaging/transactions.hpp`](../messaging/transactions.hpp)), so you
   still need keys at external effects and inboxes at sinks.

   </details>
8. How do chargebacks fit?
   <details><summary>Answer</summary>

   A late external reversal: days to months later the PSP debits the amount plus a fee. The intent
   moves `succeeded → disputed` (section 5) and a `dispute` journal debits seller payable (or a loss
   account if the balance is insufficient) and credits PSP clearing. Winning posts a
   `dispute_reversal` journal and returns the intent to `succeeded`; losing is terminal
   (`dispute_lost`). Payout reserves exist to fund this; evidence submission is a deadline-driven
   workflow.

   </details>
9. Multiple currencies?
   <details><summary>Answer</summary>

   Accounts are single-currency and journals balance per currency. A conversion posts to an FX
   account pair at the executed rate (stored on the journal); rounding goes to an explicit
   rounding account.

   </details>
10. Active-active in two regions?
    <details><summary>Answer</summary>

    Across merchants yes (home region per merchant), for one payment no: two regions confirming
    one intent can double charge. Per-payment cross-region strong consistency needs a consensus
    store and tens of ms per commit ([`consensus`](../consensus/)); most designs accept minutes of
    regional RTO instead.

    </details>
11. Reconciliation finds a PSP charge with no record. What happened?
    <details><summary>Answer</summary>

    A crash or timeout between the PSP call and recording the result that recovery never resolved,
    or a PSP ignoring our key. If the intent exists, adopt (post capture, complete, notify);
    otherwise refund. Then fix the recovery gap and add the case to the break taxonomy.

    </details>

### Variants to practice

1. **Add stored-value wallets: users hold balances and pay each other instantly, and 30% of payments become wallet-to-wallet transfers.**

   <details><summary>What changes</summary>

   The design keeps journals single-shard by co-locating a merchant's accounts (6.2), but two random
   users land on the same of 8 shards only 1 time in 8, so 87.5% of P2P journals become cross-shard,
   and the sender's side carries an invariant (its balance may not go negative). The decision that
   flips is single-shard ACID as the default posting path: either run each transfer as an idempotent
   saga through per-shard suspense accounts, debiting the sender first so a failure compensates with
   a refund rather than conjuring money, or re-run the decision matrix, where cross-shard
   transactions push you toward NewSQL ([`principal`](../principal/),
   [`architecture`](../architecture/)). Only debits need the guarded update; credits to a popular
   recipient can be split sub-accounts like the hot revenue row. Wallet balances are now customer
   funds held by you, so reconciliation gains a daily check that total wallet liabilities equal the
   safeguarded bank balance.

   </details>

2. **Sellers demand instant payouts seconds after capture instead of after a reserve window.**

   <details><summary>What changes</summary>

   The reserve window of 6.5 exists so refunds and chargebacks come out of the seller's balance;
   removing it moves that credit risk onto the platform's cash, at an assumed 0.1% dispute rate
   about \$3 M/day of the \$3 B/day volume. The decision that flips is payout timing as a fixed
   timer: instant payout becomes a risk-scored limit per seller (history, dispute rate, a held-back
   percentage), funded by a platform account allowed to go negative and recovered from future
   captures. Push-to-card and real-time bank rails are irrevocable, so the payout attempt id is the
   rail's idempotency key, a timeout is `unknown` exactly like a PSP timeout, and the guarded
   seller-payable update must read the ledger primary, which puts outbox and CDC lag (< 5 s p99) on
   the critical path ([`architecture`](../architecture/) sagas, [`reliability`](../reliability/)).

   </details>

3. **Bank debits (ACH and SEPA Direct Debit) become 40% of pay-in volume.**

   <details><summary>What changes</summary>

   A bank debit is submitted in batch files, not as an RPC with a deadline, and fails late: ACH
   returns arrive mostly within two banking days but unauthorized consumer debits can be returned
   for 60 days, and SEPA payers can claim refunds for 8 weeks (13 months if unauthorized). The
   decision that flips is that `succeeded` is final at capture (only a card dispute could reopen it): the state machine gains
   `pending_settlement` and a late `returned` transition, and the ledger credits sellers to a
   pending balance that becomes available only after a per-rail return window. Idempotency moves
   from a PSP key to the (file, trace number) of each entry, and a resubmitted file must not
   double-debit. Return files join reconciliation as a fourth input, and the payout reserve becomes
   a function of rail mix rather than one window ([`api_design`](../api_design/)).

   </details>

4. **A regulator requires RPO = 0 and RTO under one minute on the loss of a whole region.**

   <details><summary>What changes</summary>

   Section 7 replicates synchronously only across zones and asynchronously across regions, then
   reconciles the last seconds against PSPs before a failover that takes minutes; both numbers now
   fail. The decision that flips is the storage choice of section 2: synchronous cross-region commit
   needs a consensus-replicated store across at least three regions (two cannot keep a majority
   after losing one), which is the multi-region weight that tips the decision matrix to NewSQL
   ([`consensus`](../consensus/), [`principal`](../principal/)). Each commit on the confirm path now
   pays an inter-region round trip, tens of ms: two or three commits still fit the 300 ms overhead
   budget, and end-to-end latency is still dominated by the PSP. Because every attempt row commits
   before the PSP call, the surviving region's recovery workers know every in-flight attempt and
   resolve them by attempt id, so failover needs no reconciliation pause. Keep a home region per
   merchant anyway: it places the consensus leaders for that merchant's rows next to its traffic, so
   most commits pay one cross-region round trip, not two.

   </details>

## 15. Real-world references

- **Stripe:** Brandur Leach, *Designing robust and predictable APIs with idempotency*, Stripe blog,
  2017; and *Implementing Stripe-like Idempotency Keys in Postgres*, brandur.org, 2017 (atomic
  phases and recovery points). Stripe's 2023 annual letter reported about \$1 trillion of total
  payment volume.
- **Airbnb:** *Avoiding Double Payments in a Distributed Payments System*, Airbnb engineering
  blog, 2019: the Orpheus idempotency library, with pre-RPC, RPC and post-RPC phases around the
  remote call.
- **Square (Block):** *Books*, an immutable double-entry accounting database service, Square
  engineering blog (around 2019).
- **Uber:** LedgerStore, immutable storage for its financial ledgers, Uber engineering blog (2024).
- **Shopify:** *10 Tips for Building Resilient Payment Systems*, Shopify Engineering, 2022.
- **Modern Treasury:** *Accounting for Developers* series (2022) on double-entry for engineers.
- **TigerBeetle:** an open-source database built for double-entry transfers with idempotent ids.
- **Race conditions on money:** Warszawski and Bailis, *ACIDRain*, SIGMOD 2017 (Flexcoin and
  Poloniex, 2014).
- **Theory:** Garcia-Molina and Salem, *Sagas*, SIGMOD 1987; Pat Helland, *Life beyond Distributed
  Transactions*, CIDR 2007; Jacqueline Xu, *Online migrations at scale*, Stripe blog, 2017.
- **Compliance:** PCI Security Standards Council, *PCI DSS*; EU PSD2 strong customer authentication.

Related designs: [`14-ticket-booking.md`](14-ticket-booking.md) (holds and sagas),
[`26-hotel-reservation.md`](26-hotel-reservation.md), [`07-notification-system.md`](07-notification-system.md)
(webhook delivery), [`04-unique-id-generator.md`](04-unique-id-generator.md).
