# Design Google Docs collaborative editing

> **Asked at:** productivity and collaboration companies (Google, Microsoft, Notion, Figma, Atlassian, Dropbox), developer tools (GitHub, Replit), any company with shared documents · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`replication`](../replication/) (OT vs CRDT, RGA, Lamport clocks), [`networking`](../networking/) (WebSockets, connection servers, reconnect storms), [`consensus`](../consensus/) (leases, fencing tokens), [`architecture`](../architecture/) (event sourcing, snapshots), [`storage_engines`](../storage_engines/), [`blob_storage`](../blob_storage/)
> **Prerequisite reading:** [`replication/crdt.hpp`](../replication/crdt.hpp) (`RGA`, `ot_transform`), [`networking/ws_fanout.hpp`](../networking/ws_fanout.hpp), [`consensus/lock.hpp`](../consensus/lock.hpp), [`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Two people type into the same paragraph at the same moment, on different continents, one of
them on a train. Both must see their own keystrokes instantly, both must end with the same
document, and nothing either typed may be lost. The interview tests whether you can make
concurrent edits **converge** (OT or CRDT), put **one ordering point per document** in the right
place, keep it correct when it fails over, and pay for presence and history without going broke.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: text only or rich text, editors per doc, offline, history, comments | Scope of the merge problem |
| 5–10 | Estimates: concurrent editors, ops/s, fan-out frames/s, op log bytes | Per-doc rate is tiny, the total is large; presence dominates fan-out |
| 10–15 | APIs: REST for documents, WebSocket protocol for ops, acks, presence | Revision numbers, idempotent resend |
| 15–25 | High-level design: gateways, per-document session owner, op log, snapshots | One ordering point per document |
| 25–45 | Deep dives: OT vs CRDT, session ownership and failover, storage/history, presence, offline | Convergence, fencing, numbers |
| 45–60 | Scaling, multi-region placement, failure modes, cost | Latency vs placement, the real cost drivers |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Plain text or rich text (bold, lists, tables, images)? | Formatting spans add conflict cases (overlapping bold and italic) |
| How many simultaneous editors per document? | Tens: one server per doc is easy; thousands of viewers need a fan-out tier |
| Offline editing: minutes, hours, days? | Hours: a server-ordered design rebases queued ops; days or peer-to-peer: a CRDT |
| Version history and restore? | Requires a durable op log or periodic revisions |
| Comments and suggestions? | Anchors must survive edits around them |
| Sharing and permissions? | Every op is authorized; revocation mid-session |

**Functional:** create, open and edit documents with real-time co-editing; see collaborators'
cursors and selections; version history with restore; comments anchored to text; offline edits
that merge on reconnect; sharing with viewer/commenter/editor roles.

**Non-functional:**

| Property | Target |
|---|---|
| Local echo | Immediate (optimistic, no network wait) |
| Remote edit visible | p99 < 300 ms within a region, < 500 ms across continents |
| Durability | An acknowledged op is never lost (RPO = 0 for acked ops), including on the loss of a whole region |
| Convergence | All replicas reach the same document once they have seen the same ops |
| Intention preservation | A user's run of typed characters stays together; no interleaving of concurrently typed words |
| Availability | 99.95% for editing; read-only fallback when the doc's session is unavailable |
| Scale | ~100 M daily editors; tens of active editors per doc (Google documents that up to 100 people can have a file open to view, comment or edit at the same time; beyond that only the owner and some editors can edit) |

**Reading the targets:** p99 < 300 ms means that for 99 of every 100 edits the others see the change
in less than 300 ms. 99.95% availability allows about 22 minutes of failure in 30 days.

**Out of scope:** layout/rendering, spreadsheets' formula engine, full-text search (an indexer
consumes the op log), import/export.

## 2. Back-of-the-envelope estimates

**Assumptions.** 100 M daily editors; 30 min of editing per editor per day; peak = 2x average; while
a doc is open a client sends one op batch every ~2 s on average (while typing, Nagle-style: send at
once if no batch is in flight, otherwise accumulate keystrokes until the ack; idle otherwise); 150 B
per batch on the wire; 1.3 editors per active doc (most docs are edited alone); 0.6 other editors
receive each op on average; cursor/presence updates throttled to 5/s while moving, 0.5/s average; 5
billion documents, 50 KB average snapshot.

Why 0.6 and not 0.3: shared documents produce more edits. If 80% of the documents have 1 editor, 10%
have 2 and 10% have 3, the mean is 1.3 editors, but an average edit is seen by (0.1 x 2 x 1 + 0.1 x
3 x 2) / 1.3 = 0.6 others.

| Quantity | Computation | Result |
|---|---|---|
| Concurrent editors | 100 M x 30 min / 1,440 min = 2.08 M (each is there for 30 of the 1,440 minutes of a day); x 2 | **2.08 M avg, 4.17 M peak** |
| Op batches/s | 2.08 M x 0.5/s; x 2 | **1.04 M avg, 2.08 M peak** |
| Active documents | 2.08 M / 1.3; x 2 | **1.6 M avg, 3.2 M peak** |
| Outbound frames/s | acks 1.04 M + broadcasts 1.04 M x 0.6 + presence 2.08 M x 0.5 x 0.6 = 1.04 + 0.62 + 0.62 M | **2.28 M avg, 4.56 M peak** |
| Connection servers, by memory | 4.17 M / 700k connections per box (the [`networking`](../networking/) `ConnServerSpec`: 64 GB, half usable, 32 KB per connection = 1.05 M by memory, capped by the 1 M file-descriptor limit, x 70% target) | 6 boxes |
| Connection servers, by frames | 4.56 M / (200k frames/s x 0.7) | **33 boxes** + N+2 = 35: fan-out-bound |
| Session server RAM | 3.2 M docs x ~100 KB (doc model + recent ops + presence) | 320 GB → 10 x 64 GB boxes at 50%; x 1.5 so losing one of 3 zones still fits, + 1 = **16 boxes** |
| Session server CPU | 2.08 M ops/s x ~20 µs (transform + apply + encode; assumption) | ~42 cores busy |
| Op log writes | 2.08 M x 150 B; daily: 1.04 M x 86,400 x 150 B | **312 MB/s peak; 13.5 TB/day** |
| Op log nodes | 2.08 M appends/s x 3 replicas = 6.24 M replica appends/s / ~40k per node (16 vCPU, NVMe, leader + follower work; assumption to replace with a load test) | **~160 nodes** |
| Snapshots | 5 billion x 50 KB | **250 TB** |
| Snapshot write rate | 1.04 M ops/s / one snapshot per ~500 ops (6.3) x 50 KB | ~2,080/s, **~104 MB/s** |

**So what.**
1. **Per document the rate is tiny** (a few ops/s, tens at most); the total is ~2 M ops/s. Shard by
   document and give each document **one ordering point**: no cross-document coordination exists.
2. **The connection tier is fan-out-bound, not memory-bound** (33 vs 6 boxes), and a quarter of
   the frames are presence. Throttling cursors is a capacity decision.
3. **The op log dominates storage growth (13.5 TB/day) and the bill (2 M consensus appends/s,
   ~160 nodes)**: the append path's batching and the history-retention policy are the main cost
   decisions.
4. **Latency is geography.** Typing needs no round trip (local echo); remote visibility is
   one hop to the doc's owner, one durable commit and one hop back: place the owner near the
   editors (the budget is in 6.2).
5. **Everything for a live doc fits in RAM** (~100 KB per doc), so the session server applies ops in
   memory and only appends to a durable log.

## 3. API design

**REST** (documents, history, sharing):

```http
GET /v1/docs/d_7Hq2                      → {"id": "d_7Hq2", "rev": 1042, "snapshot_rev": 1000,
                                             "content": {...}, "ops_since_snapshot": [...], "role": "editor"}
GET /v1/docs/d_7Hq2/revisions?page_size=50&page_token=...
POST /v1/docs/d_7Hq2/revisions/980:restore        (a restore is a new op batch, not a rewind)
PUT /v1/docs/d_7Hq2/acl/u_42  {"role": "commenter"}   If-Match: "acl-v17"
```

**WebSocket protocol** (one connection per open document tab, JSON shown; binary in production):

```json
{"type": "ops", "doc": "d_7Hq2", "client": "c_9f", "seq": 17, "base_rev": 1041,
 "ops": [{"retain": 120}, {"insert": "hello", "attrs": {"bold": true}}, {"retain": 3310}]}
```

```json
{"type": "ack", "seq": 17, "rev": 1043}
{"type": "remote", "rev": 1042, "client": "c_3a", "user": "u_7", "ops": [{"retain": 118}, {"delete": 2}]}
{"type": "presence", "user": "u_7", "anchor": 118, "head": 124, "rev": 1042}
```

- `base_rev`: the last server revision the client had applied when it created the batch. The
  server transforms the batch against every op committed after `base_rev`.
- `(client, seq)` makes resends **idempotent**: after a reconnect the client resends unacked
  batches; the server recognises `seq` ≤ the last committed `seq` for that client and re-acks.
- **One batch in flight per client** (Jupiter/Google Docs style): the client keeps `sent` (awaiting
  ack) and `pending` (typed since), transforms both against incoming remote ops, and sends
  `pending` after the ack. This keeps the server's work to one transform path.
- Errors: `{"type": "error", "code": "permission_denied" | "rev_too_old" | "doc_moved"}`;
  `rev_too_old` (base older than retained history) forces a reload; `doc_moved` carries the new
  owner. Rate limits per connection (ops/s and bytes/s) stop a runaway script from flooding a doc.

## 4. Data model and storage choice

| Table / store | Key | Contents | Store and why |
|---|---|---|---|
| `docs` | `doc_id` | owner, title, `current_rev`, `snapshot_rev`, `snapshot_uri`, `home_region`, `owner_epoch` | Sharded relational: transactional metadata, small |
| `acl` | `(doc_id, principal)` | role, version | Relational; plus `shared_with(principal, doc_id)` maintained async for "shared with me" |
| `op_log` | `(doc_id, rev)` | client, seq, user, ops bytes, server time | **Leader-based consensus log** (Spanner, CockroachDB, a TiKV-style multi-Raft KV): ordered range reads per doc, conditional append committed by one leader-to-majority round trip, leader placed in the doc's home region (section 6.2) |
| `client_seq` | `(doc_id, client)` | last committed `seq` | Same key prefix as `op_log`, so the same range: updated in one single-range transaction with the append |
| `snapshots` | `doc_id/rev` | serialized document | Object storage: 250 TB, cheap, immutable ([`blob_storage`](../blob_storage/)) |
| `revisions` | `(doc_id, rev)` | authors, time range, label | Wide-column: the version-history UI lists these, not raw ops |
| `comments` | `(doc_id, comment_id)` | thread, anchor (start/end positions + rev) | Relational or document store |

```text
op_log row:  key = ("d_7Hq2", rev 1043)
             value = {client: "c_9f", seq: 17, user: "u_42", ts: 1763469128512,
                      ops: [retain 120, insert "hello" {bold}, retain 3310]}
append rule: write rev N only if rev N does not exist AND owner_epoch matches  (compare-and-set)
```

| Access pattern | Path | Rate |
|---|---|---|
| Open doc | `docs` row → snapshot from object storage → `op_log` range `(snapshot_rev, current_rev]` | ~thousands/s |
| Commit op | conditional append `op_log(doc, rev)` + `client_seq` | **2.08 M/s peak**, spread over millions of docs |
| Version history | `revisions` by `doc_id` descending, keyset pages | low |
| Restore | read snapshot at or below target rev + ops, diff against current, commit as a new op | rare |
| Shared with me | `shared_with` by principal | per page load |
| Search indexing | CDC over `op_log` → indexer | async |

**Why a leader-based consensus log, and not Bigtable, Cassandra or one relational primary?** The
requirements are 2 M conditional appends/s, per-doc order, RPO = 0 on a region loss, and a commit
inside the ~45 ms p99 slot of the 300 ms budget (section 6.2). Bigtable's replication between
clusters is asynchronous (Google documents it as eventually consistent), so a region loss loses the
lag's worth of acked ops: RPO > 0. Cassandra's conditional write is a lightweight transaction:
Paxos, about four round trips, and with replicas in three regions ~25 ms apart that is ~100 ms at
p50 and ~180 ms at p99; the commit appears twice in the section 6.2 sum (its own row and inside the
wait for the previous ack), which pushes the p99 sum to ~560 ms. A single relational primary
cannot take 2 M writes/s. A range-partitioned consensus store commits in **one** round trip from
the range's leader to the nearest majority, and lets you pin each range's leader to the region
where the doc's owner runs (Spanner's leader region, CockroachDB lease preferences), so the owner →
leader hop is in-region. Keys sort by `(doc_id, rev)`, so a doc's ops are contiguous and the store
splits hot or large ranges by itself.

**Sizing it.** 2.08 M appends/s x 3 replicas = 6.24 M replica appends/s; at an assumed ~40k per
16-vCPU NVMe node (leader and follower work together) that is **~160 nodes** across the three
regions of each geography. Losing a region removes a third of the replicas *and* a third of the
work, so survivors keep the same per-node rate (moved leaders add some). Storage: the 30-day window
of 6.3 (101 TB compressed) x 3 replicas = 303 TB, ~1.9 TB per node. Lever: owners batch the
appends bound for one range into a single proposal every millisecond (group commit), which can cut
the per-append cost several-fold; measure before you count on it.

## 5. High-level design

```mermaid
flowchart LR
    C1["Editor client A<br/>local doc + op buffers"] --> LB["L4 load balancer<br/>WebSockets"]
    C2["Editor client B"] --> LB
    LB --> GW["Connection gateways<br/>sockets, auth, throttling"]
    GW --> ROUTE["Session directory<br/>doc to owner, leases"]
    GW --> SESS["Document session servers<br/>one owner per doc,<br/>transform, order, presence"]
    ROUTE --> COORD["Coordination service<br/>Raft-based, leases"]
    SESS --> LOG[("Op log<br/>multi-Raft ranges,<br/>leaders near owners")]
    SESS --> SNAPW["Snapshot workers"]
    SNAPW --> SNAP[("Snapshot store<br/>object storage")]
    SESS --> META[("Docs and ACL DB")]
    API["REST API<br/>open, history, sharing"] --> META
    API --> SNAP
    API --> LOG
    LOG -->|"CDC"| IDX["Search indexer"]
    LOG -->|"CDC"| HIST["History compactor<br/>revisions"]
```

- **Connection gateways** hold WebSockets (stateless besides sockets), authenticate, throttle
  presence, and forward each doc's frames to that doc's **owner**.
- **Session directory** maps `doc_id` → owner with a lease. Gateways cache it; a `doc_moved` error
  refreshes it. Ownership leases come from a Raft-based coordination service (etcd/ZooKeeper-like,
  [`consensus`](../consensus/)): consensus for the control plane only, never per keystroke.
- **Document session server** (the owner) keeps the live document in memory, transforms each
  incoming batch against ops since its `base_rev`, assigns the next `rev`, appends it to the op log
  (conditional on `rev` and `owner_epoch`), then acks the sender and broadcasts to other editors.
  It also relays presence, which is never persisted.
- **Op log** is the source of truth (event sourcing: the document is a fold of its ops,
  [`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp)); **snapshots** bound replay
  cost; the **history compactor** produces the revision list; the **indexer** feeds search.

**Critical path: two concurrent inserts.**

```mermaid
sequenceDiagram
    participant A as Client A
    participant G as Gateway
    participant S as Doc owner
    participant L as Op log
    participant B as Client B
    Note over A,B: both at rev 41, text is cat
    A->>G: ops seq 5 base 41, insert s at 3
    B->>G: ops seq 9 base 41, insert b at 0
    G->>S: forward A batch
    G->>S: forward B batch
    S->>S: A batch based on 41, nothing newer, becomes rev 42
    S->>L: append rev 42 if absent and epoch 7
    L-->>S: ok
    S-->>A: ack seq 5 rev 42
    S-->>B: remote rev 42, insert s at 3
    S->>S: B batch based on 41, transform against rev 42, insert b at 0 unchanged
    S->>L: append rev 43 if absent and epoch 7
    L-->>S: ok
    S-->>B: ack seq 9 rev 43
    S-->>A: remote rev 43, insert b at 0
    Note over A,B: both clients now read bcats
```

Client B received rev 42 while its own batch was still unacked, so it transformed rev 42 against its
`sent` op: B's local insert at 0 shifts A's insert from index 3 to 4, giving `bcats`. Client A has
nothing pending and applies rev 43 (insert at 0) as is. Both converge on `bcats`; the server needs
only the TP1 property because it imposes one order. TP1 says: doing $a$ and then $b$ adjusted for
$a$ gives the same text as doing $b$ and then $a$ adjusted for $b$.

## 6. Deep dives

### 6.1 The merge algorithm: OT, CRDT, locks or last-writer-wins

Index-based edits don't commute: in [`replication/crdt.hpp`](../replication/crdt.hpp), applying random
edit pairs in both orders without transformation diverges in **1,990 of 3,000** pairs.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Paragraph locks | One editor per paragraph | Trivial merge | Not real-time co-editing; lock leaks | Legacy CMS |
| LWW per field | Server orders, last write wins per property | Simple; Figma uses it for object properties | Loses concurrent text edits inside a field | Structured objects, not prose |
| **OT through a central server** (Jupiter, Google Docs) | Transform each op against concurrent ones; the server's order needs only TP1 | Small ops and metadata; mature; history is a plain op list | Transform functions for every op-type pair (rich text grows them); long offline rebases are costly; correctness without a server needs TP2 | **Online-first editor with a server** |
| Sequence CRDT (RGA, YATA/Yjs, Automerge) | Unique id per character; inserts reference neighbours; merge is commutative | No central order needed; offline for days; peer-to-peer | Metadata per character and tombstones (compacted by run-length encoding in Yjs); some CRDTs interleave concurrent words | Local-first, P2P, long offline, edge relays |

The module's numbers: OT's TP1 holds on **3,000/3,000** pairs. That is a test, not a proof: no
failure in 3,000 tries still allows about 1 failure in 1,000. Without a server, three concurrent ops
break the simple transform's TP2 on **47 of 3,000** triples, which is why practical OT keeps a
central server. TP2 says: adjusting a third op for $a$ and then $b$ gives the same op as adjusting
it for $b$ and then $a$. `RGA` converges in **300/300** runs of 3 replicas x 30 concurrent edits.

**Metadata arithmetic.** A naive per-character CRDT id (8-byte counter + 8-byte replica) is 16 B
per 1-byte character: a 50 KB document carries ~800 KB of ids plus tombstones for every deleted
character. Run-length compaction (one item per run of characters typed consecutively by one
client) brings typical overhead down to a small multiple of the text; tombstones can be collected
only when every replica has seen the delete, which a server makes easy (new clients load a
compacted snapshot).

**Choice:** OT through the per-document owner, because the product is online-first and a server is
already required for permissions, durability and fan-out; offline sessions of hours are handled by
rebasing the client's queued ops (6.5). Revisit for local-first or peer-to-peer requirements, where
a sequence CRDT ordered (not merged) by the same server gives the same architecture with offline
merges for free. Either way the merge rule guarantees convergence, not meaning: two people fixing
the same typo differently converge to both fixes.

### 6.2 One owner per document: routing, durability and failover

The ordering point must be unique. Two owners for one doc (a GC pause, a partition) would assign
two different ops to `rev 1043` and clients would diverge.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Consistent hashing of `doc_id` over session servers | Gateways compute the owner | No directory | Membership changes move docs mid-session; two nodes can disagree on membership | Small fleets |
| **Directory + leases + fencing** | Owner holds a lease with an increasing epoch; op log appends are conditional on `rev` and epoch | Exactly one writer per doc, even with stale owners | Directory and coordination service to run | **Default** |
| Raft group per document | Each doc's ops replicated by consensus | Strongest, no external log | Millions of Raft groups; heavy | Rarely; multi-raft stores do this per range, not per doc |

**Choice:** a directory with leases from a Raft-based coordination service, and the decisive
trick: the **op log append is a compare-and-set** (`rev` must not exist, `owner_epoch` must match),
exactly the `append(..., expected_version)` of [`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp)
and the fencing token of [`consensus/lock.hpp`](../consensus/lock.hpp). A paused old owner that wakes
up cannot commit: its epoch is stale. The lease only provides liveness; the conditional append
provides safety.

**Durability before ack, and where the log's replicas live.** The owner acks (and broadcasts)
only after the append is durable on a replicated log; acking from memory would lose acked ops on
a crash. Where the quorum lives is the RPO decision (the log is the leader-based consensus store of
section 4, so a commit is one leader-to-majority round trip). A 3-zone quorum in one region commits in
~1.5 ms (the "3 zones, 1 region" row of [`consensus/quorum_latency.hpp`](../consensus/quorum_latency.hpp))
but loses the replication lag's worth of acked ops if the region dies. A quorum over **3 regions
in one geography** commits in ~25.5 ms ("3 US regions", leader in the middle) and survives a region
loss with RPO = 0. Local echo means no typist ever waits for that commit, so check the
remote-visibility budget instead (in-region editors, owner co-located with the log leader; one-way
client latency p50 15 ms / p99 50 ms):

| Step | p50 | p99 |
|---|---|---|
| Wait for the previous batch's ack (one batch in flight, section 3) | ~0 ms | 145 ms (= uplink + commit + downlink) |
| Sender → gateway → owner | 16 ms | 51 ms |
| Transform + apply | < 1 ms | 1 ms |
| Durable commit, 3-region quorum | 26 ms | 45 ms |
| Owner → gateway → receiver | 16 ms | 51 ms |
| **Sum** | **~60 ms** | **~293 ms** (sum of per-step p99s: a cautious planning number, not a guarantee) |

By this cautious sum it just fits the 300 ms SLO, and the table shows why the choice is constrained:
a quorum across continents (75–160 ms commit) or a sender-side batching timer of 100–200 ms would
each break it; the one-in-flight rule already doubles the worst case. Cross-continent editors
(sender in Europe, owner in the US: ~90 ms one way at p99) add up to ~450 ms, inside the 500 ms
target.

**Percentiles do not add up.** The sum is made of seven step p99s (the wait row has three), and each
is missed by 1% of edits. So up to 7% of edits can miss one of them, and the sum is sure to cover
only 93% of edits. Usually, though, the steps are not all slow together. Simulating one typist (6
keys/s) with independent steps gives a p99 of about 150 ms for this design, about 300 ms with the
cross-continent quorum or a 200 ms timer, and 340 ms with the Cassandra transaction of section 4:
the same choice wins. Plan with the sum, then measure the real end-to-end p99 (section 10).

**Failover.** The owner dies → its lease expires (say 5 s) → the directory assigns a new owner with
epoch + 1 → it loads the latest snapshot plus the log tail (≤ 500 ops, milliseconds) → clients
reconnect and resend unacked batches, deduped by `(client, seq)`. Editing pauses for roughly the
lease timeout; no acked op is lost and no op is applied twice.

### 6.3 Storage: op log, snapshots and history

Opening a doc replays ops since the last snapshot. With a snapshot every $N$ ops, a load replays
about $N/2$; each snapshot costs $C$; with $r$ loads per appended op, the cost per op is $C/N$ for
snapshots plus $rN/2$ for replays. A larger $N$ makes the first smaller and the second larger, and
the sum is smallest where they are equal: $N^\ast = \sqrt{2C/r}$ (derived in
[`architecture`](../architecture/)). Assume a snapshot costs as much as ~500 op applies (serialize
and upload 50 KB) and a session commits ~200 ops per open, so $r = 1/200 = 0.005$:
$N^\ast = \sqrt{2 \cdot 500 / 0.005} = \sqrt{200{,}000} \approx 447$. Snapshot every ~500 ops
**and** when the last editor leaves, so the next open replays almost nothing.

| History option | Storage per day of edits | Restore granularity | Cost |
|---|---|---|---|
| Keep every op forever | 13.5 TB/day raw, ~4.9 PB/year | Keystroke | Too expensive at this scale |
| **Every op for 30 days, then revisions** | ~101 TB at 4x compression for the 30-day window, plus a revision snapshot per editing session | Keystroke for 30 days, then per session | **Default** |
| Snapshots only | 250 TB of current snapshots + periodic versions | Coarse | Loses who-typed-what |

The history UI shows **revisions** (author set and time range per editing session), not raw ops;
older ops are folded into revision snapshots by the history compactor, which reads the op log via
CDC. A restore never rewrites history: it computes the diff from the current document to the old
revision and commits it as a new op, so collaborators converge on the restore like any edit.

### 6.4 Presence, cursors and fan-out

Presence (who is here, where their cursor is, what they selected) is a quarter of all frames and
every collaborator's cursor moves on every keystroke.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Treat presence like ops | Persist and order every cursor move | Consistent | Doubles log writes for data nobody needs tomorrow | Never |
| **Ephemeral, throttled, via the owner** | Clients send at most 5 updates/s; the owner keeps the latest per user in memory and broadcasts coalesced updates | Cheap; consistent with the op order (positions carry `rev`) | Lost on owner failover (clients resend) | **Default** |
| Separate presence service with pub/sub | Gateways publish/subscribe per doc channel | Offloads owners; scales to many viewers | Positions may refer to a rev the receiver hasn't applied yet | Docs with thousands of viewers |

**Cursor positions must be transformed** like ops: a cursor at index 118 at `rev 1042` moves to
120 if `rev 1043` inserted two characters before it. Presence frames carry the `rev`, and
receivers transform them through any ops they have applied since. (In a CRDT design a cursor
anchors to a character id instead and needs no transformation.)

**Large audiences.** A company all-hands doc with 20 editors and 5,000 viewers: the owner sends one
copy per *gateway* that hosts viewers, and gateways fan out locally: at most 35 copies instead of
5,000. In general, take $g$ viewers, each online with chance $p$ on one of $S$ gateways. All of them
miss a given gateway with chance $(1 - p/S)^g$, so the average is
$E[\text{copies}] = S(1 - (1 - p/S)^g)$, never more than $S$ ([`networking`](../networking/)).
Viewers get batched updates every ~250 ms and no cursor stream beyond the editors'.

### 6.5 Offline edits, reconnects and rich text

**Offline.** The client keeps editing its local copy and queues ops with `base_rev` = the last
rev it saw. On reconnect it fetches ops since `base_rev`, transforms its queue against them
(client-side, the same TP1 transform), and sends the result as normal batches. Cost is
$O(k \cdot m)$ transforms for $k$ queued and $m$ missed ops: an hour offline against an active doc
(say 2,000 x 2,000) is 4 M transforms of ~1 µs, a few seconds on the client. Days offline against
a busy doc is where a CRDT's merge (or forcing a "conflicting copy") becomes preferable. If the
user lost edit permission while offline, the server rejects the batch and the client offers the
text as a suggestion or a copy.

**Reconnect storms.** A gateway deploy drops ~120k sockets (4.17 M over 35 boxes) at once. With
lockstep 1 s retries the [`networking`](../networking/) simulation needs 109 s until all 50,000
clients are back (55.1 s for half of them) and burns 2.5 M refused handshakes. Exponential backoff
with full jitter (before retry $k$ = 0, 1, 2, ..., wait a random time between 0 and the smaller of a
cap and $\text{base} \times 2^k$) needs 59.8 s for all and 5.1 s for half. Drain gateways gradually
and send a "reconnect after" hint.

**Rich text.** Formatting is the second conflict surface: A bolds words 1–5 while B italicizes
3–8 and C inserts text at 5. Model formatting as **marks** (attribute ranges) whose boundaries
are transformed like positions, with explicit rules for whether text inserted at a boundary
inherits the mark (Peritext formalizes this for CRDTs). Structural elements (tables, lists) are
separate nodes with their own ops, which keeps transform functions per node type manageable.

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| **10x editors** | Gateway fan-out (330 boxes), op log 135 TB/day and ~1,600 consensus-log nodes | Coalesce ops and presence into fewer frames, permessage compression; group commit per log range; shorten fine-grained history to 7–14 days |
| Viral doc (100k viewers) | One owner's broadcast | Viewer fan-out tree via gateways; viewers on a delayed, batched stream; editor cap per doc |
| Huge documents (books, 10 MB) | Load time, transform cost | Split into sections with independent op sequences; lazy-load sections |
| **Multi-region** | Cross-continent editors pay RTT | Owner and log leader live in the doc's **home geography** (log quorum over 3 regions there, 6.2); move ownership toward the active editors (handoff = lease transfer + epoch bump, and a log-leader move); a US–Europe editor pays ~75 ms RTT per op round trip, invisible thanks to local echo |
| 100x | Directory and coordination load | Partition the directory by doc range; leases per batch of docs |

Ops are small and per-document, so multi-region is a placement problem, not a consistency
problem: there is never more than one owner, wherever it lives.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Session server crash | Lease expiry | New owner (epoch + 1) loads snapshot + tail; clients resend unacked ops | 5–10 s "reconnecting", no lost acked edits |
| Paused old owner wakes up | Conditional append fails on epoch | Stale owner steps down; its unacked ops are resent by clients to the new owner | None |
| Gateway crash | Socket close | Clients reconnect with jitter to another gateway | Seconds |
| Op log unavailable | Append errors | Stop acking; clients keep editing locally and buffering | "Saving..." indicator; nothing lost |
| Client bug sends a malformed op | Validation on the owner | Reject, force client reload from snapshot | That client reloads |
| Divergence bug (transform error) | Periodic checksums of document state sent by clients vs owner | Client resyncs from the owner's state; incident | Brief flicker |
| Region outage | Health checks | Reassign ownership to a surviving region of the doc's 3-region log quorum; the log is already there (synchronous, 6.2) | ~10–30 s "reconnecting", no acked op lost; a doc whose log was single-region would lose its replication lag |
| Coordination service down | Lease renewals fail | Existing owners keep leases until expiry; no new assignments | Opening new docs fails; open ones continue briefly |

The checksum row is cheap insurance: OT bugs are subtle, and a hash of the document at a given
`rev` compared between client and owner turns silent divergence into an alert.

## 9. Security, privacy and abuse

- **Authorization on every op**, not only at connect: the owner checks the role cached with a
  short TTL and listens for ACL change events, so revocation takes effect within seconds and the
  revoked user's socket is closed.
- **Viewer and commenter** connections receive ops but cannot send them; comment ops go through a
  separate path.
- **Link sharing** ("anyone with the link") uses unguessable tokens; rate-limit document opens per
  token to stop scraping.
- **Abuse:** per-connection limits on ops/s and bytes per op; a maximum document size; spam
  detection on publicly editable docs.
- **Encryption:** TLS in transit, encryption at rest; customer-managed keys for enterprise tenants.
  End-to-end encryption is possible only if the server cannot read ops, which rules out
  server-side transformation, search and previews: a real product trade-off.
- **Privacy:** presence reveals who is reading; let organizations control visibility; history keeps
  deleted text, so "delete forever" must purge op log and snapshots.

## 10. Observability and SLOs

| SLI | SLO | Alert |
|---|---|---|
| Op commit latency (receive → durable → ack) | p99 < 100 ms in-region | p99 breach for 5 min |
| Remote visibility latency (sender's send → receiver's apply, sampled) | p99 < 300 ms in-region | Breach |
| Ack-before-durable violations | 0 | Any |
| Divergence checksum mismatches | 0 | Any (page) |
| Session failover time | p99 < 10 s | Above |
| Docs opened in read-only fallback | < 0.01% | Above |
| Reconnect rate per gateway | Baseline | Spike (deploy or network issue) |

Dashboards: ops/s and frames/s per gateway, owners per session server, lease churn, op log append
latency, snapshot lag (ops since last snapshot, p99), transform time per batch.

## 11. Cost

Approximate on-demand list prices; use for ratios. Machines are counted for an average month (730 h)
and traffic for 30 days (2,592,000 s); the 1.4% difference does not matter here.

| Item | Arithmetic | Monthly |
|---|---|---|
| Connection gateways | 35 boxes per peak x 1.5 for regional spread = ~52 x ~\$1.50/h (64 GB) x 730 | ~\$57k |
| Session servers | 16 x ~\$1.50/h x 730 | ~\$17.5k |
| Op log (consensus store, 30 days fine-grained) | 160 nodes x ~\$1.50/h (16 vCPU, NVMe) x 730; holds 101 TB x 3 replicas = 303 TB on local NVMe | ~\$175k |
| Snapshots | 250 TB x ~\$0.023/GB | ~\$5.8k |
| Egress | 2.28 M frames/s x 150 B = 342 MB/s x 2,592,000 s = 886 TB x ~\$0.05/GB | ~\$44k |
| Cross-region log replication | 13.5 TB/day x 2 remote replicas x 30 days = 810 TB x ~\$0.02/GB | ~\$16k |
| Coordination, metadata DB, indexer | flat estimate | ~\$15k |
| **Total** | | **~\$330k/month**, about \$0.0033 per daily editor per month |

Levers: the op log is the top line and is sized by appends/s, not bytes, so owner-side group
commit (one consensus proposal per range per millisecond) is the first lever, followed by presence
throttling and coalescing (a quarter of frames, so a quarter of gateway and egress
cost), WebSocket compression, shorter fine-grained history (30 → 14 days roughly halves the
log's storage, though not its append-bound node count), and snapshotting on session end so old ops
can be archived. Giving up RPO = 0 across regions would not remove the consensus store (per-doc
CAS still needs it) but would let its quorum sit in one region and drop the \$16k replication line.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Real-time edits over WebSockets | Convergence, intention preservation, offline duration, history and permissions as explicit requirements | Ties the merge algorithm to the offline and topology requirements; states what convergence does not give (meaning) |
| Data & storage | Save the document on every change | Op log + snapshots; revision numbers; idempotent resend | Op log on a leader-based consensus store with leaders co-located with owners (Bigtable is async across regions, LWT is 4 round trips); snapshot interval derived ($N^\ast \approx 450$); history retention; restore as a forward op |
| Scaling | More WebSocket servers | Shard by doc; gateways vs owners; presence throttling | Fan-out-bound sizing; ownership placement per region; section-splitting for huge docs |
| Failure handling | Reconnect | Leases for ownership; durable before ack | Fencing by conditional append (safety) vs leases (liveness); RPO = 0 across regions checked against the latency budget; divergence checksums |
| Cost / operability | Server count | Monthly bill | Op-log appends (sized per append, about half the bill), presence and egress as top lines; per-editor unit cost |
| Evolution | Add features | OT now, CRDT later | Defines when to switch (local-first, P2P, days offline) and that the server stays either way |

**Principal-only insights.**
1. **One ordering point per document is the architecture**; OT vs CRDT is the merge function inside
   it. Documents are independent, so the system shards perfectly: consensus assigns owners and
   replicates each document's log, but never coordinates across documents.
2. **Safety comes from the conditional append, not the lease.** Leases expire on a paused process's
   schedule, not yours; the epoch-checked compare-and-set on `rev` is what makes two owners harmless.
3. **Presence is the hidden cost.** It is lossy by nature; throttling it is a capacity and egress
   decision worth about a quarter of the connection tier.
4. **The op log is the bill, and appends size it.** 2 M consensus appends/s needs ~160 nodes, about
   half the monthly cost, so group commit per range is worth more than any storage trick; 13.5 TB/day
   of ops still forces a retention policy, and revisions per editing session are what users
   actually browse.
5. **Convergence is not correctness.** Concurrent edits converge to a document nobody intended;
   suggestions, comments and visible cursors are the product's answer to semantic conflicts.
6. **Local echo buys you synchronous geo-durability.** Because no typist waits for the commit, a
   3-region quorum (~25 ms) costs nothing visible and ~\$16k/month of replication traffic, and makes
   RPO = 0 survive a region loss; the binding constraint is the remote-visibility budget (6.2),
   which also leaves no room for sender-side batching timers and cross-continent quorums. Most
   systems trade durability for latency; this one gets both because the latency that matters is off
   the critical path.
7. **The client is the hardest replica.** The `sent`/`pending` transform state machine, offline
   rebases and cursor transforms run on millions of untrusted, mixed-version clients you cannot
   hot-fix. Ship protocol versions negotiated per session, fuzz the client and server transforms
   together in a randomized simulator (the kind of check in [`replication/`](../replication/)), and
   keep the divergence checksum as the production oracle.

## 13. Common mistakes and red flags

- Sending whole-document saves (last writer wins on the entire doc).
- Index-based ops with no transformation, or OT without a central order and without TP2.
- "Use a CRDT" with no mention of metadata, tombstones or what orders storage.
- Acking ops before they are durable; persisting every cursor move.
- No plan for two owners after a pause or partition (no fencing).
- Rewinding the log on restore instead of committing a new op.
- Sizing gateways by connections alone when presence makes them fan-out-bound.

## 14. Follow-up questions

1. Why does OT need a central server in practice?
   <details><summary>Answer</summary>

   With a server imposing one order, transforms only need TP1 (two concurrent ops converge either
   way). Without it, ops can be transformed along different paths and must also satisfy TP2, which
   simple transforms violate (47 of 3,000 triples in [`replication/crdt.hpp`](../replication/crdt.hpp))
   and correct ones are notoriously hard. Jupiter and Google Docs chose the server.

   </details>
2. When would you choose a CRDT instead?
   <details><summary>Answer</summary>

   Local-first or peer-to-peer collaboration, editing offline for days, or relays without a single
   owner. You pay per-character metadata and tombstones (mitigated by run-length items and server
   snapshots) and must pick a CRDT that avoids interleaving concurrently typed words.

   </details>
3. The session server pauses for 20 s in GC and its lease expires. What happens?
   <details><summary>Answer</summary>

   A new owner with epoch + 1 takes over and commits new revisions. When the old one wakes, its
   conditional append fails (epoch mismatch or `rev` exists), it steps down, and clients that sent
   it unacked ops resend them to the new owner, deduped by `(client, seq)`.

   </details>
4. How does a client know its op was saved?
   <details><summary>Answer</summary>

   The ack with a `rev` arrives only after the append is durable on the replicated log. Until then
   the client shows "saving" and keeps the batch in `sent`; on reconnect it resends it, and the
   server re-acks duplicates.

   </details>
5. Two users bold overlapping ranges while a third types at the boundary. What happens?
   <details><summary>Answer</summary>

   Formatting is a set of marks with boundaries transformed like positions; overlapping marks
   compose (text can be bold and italic). Whether text inserted at a mark boundary inherits it is an
   explicit rule (bold usually extends at the end, links do not), which is the problem Peritext
   formalizes.

   </details>
6. How do comments stay attached to the right text as it is edited?
   <details><summary>Answer</summary>

   The anchor is a range with a `rev`; the owner transforms it through each op (or anchors it to
   character ids in a CRDT). If the anchored text is deleted, the comment becomes "orphaned" and is
   shown with the original quoted text.

   </details>
7. How does version history restore work without breaking live collaborators?
   <details><summary>Answer</summary>

   Rebuild the old revision from a snapshot plus ops, diff it against the current document, and
   commit the diff as a normal op. Collaborators receive it like any edit; history stays
   append-only, and the restore itself can be undone.

   </details>
8. Editors in Tokyo and New York edit one doc. Where does the owner live?
   <details><summary>Answer</summary>

   In one region: the doc's home region or where most active editors are, with handoff when the
   active set moves. The remote editor pays the cross-region RTT for remote visibility (local echo
   hides it for their own typing). Splitting ownership across regions would need a CRDT or
   cross-region consensus per op.

   </details>
9. How would you detect a convergence bug in production?
   <details><summary>Answer</summary>

   Clients periodically send a hash of their document at a `rev`; the owner compares with its own.
   A mismatch triggers a client resync and an alert with both op histories for replay in a test
   harness, which is how you find the transform bug.

   </details>
10. A user is removed from a document while editing offline. What happens to their edits?
    <details><summary>Answer</summary>

    On reconnect the server rejects the ops (permission denied). The client keeps the text locally
    and offers it as a suggestion request or a private copy; it never silently drops the user's work
    or applies unauthorized changes.

    </details>

### Variants to practice

1. **Regulated customers require end-to-end encryption: the servers must never see document content.**

   <details><summary>What changes</summary>

   Section 9 already notes the cost: the owner can no longer transform, validate or snapshot ops,
   and the indexer and previews lose their input. The decision that flips is where transformation
   happens: the owner becomes a sequencer of ciphertext that only assigns `rev` with the same
   conditional append, and every client deterministically transforms each batch against the ops
   between its `base_rev` and its assigned `rev`; because the order is total, TP1 still suffices.
   Snapshots are built and encrypted by clients, divergence can only be caught by the client
   checksums of section 8, and ops must be signed per member so a malicious collaborator cannot
   forge another's edits. Revocation becomes key rotation: wrap a new document key for the remaining
   members and re-encrypt the snapshot, accepting that the removed user keeps what they already
   decrypted ([`security`](../security/), [`replication`](../replication/)).

   </details>

2. **The product is a spreadsheet: sheets of 1 million cells with formulas, and 200 people editing during a financial close.**

   <details><summary>What changes</summary>

   A 1M-cell sheet at ~100 B per cell is ~100 MB in the owner's memory, 1,000x the ~100 KB per
   document that sized 16 session servers, and a 100 MB snapshot every 500 ops is unaffordable. The
   merge decision flips: concurrent edits to one cell are last-writer-wins in the owner's order (the
   Figma row of 6.1), so text OT shrinks to inside a cell, while the real transform surface becomes
   structural ops: inserting a row must shift every pending op's coordinates and every formula
   reference (`A5` becomes `A6`). Recalculation is the new bottleneck: one edit can dirty 100k
   dependent cells, so the owner keeps a dependency graph and recomputes only dirty cells
   authoritatively, while clients compute optimistically for local echo. Snapshots become chunked by
   row blocks with copy-on-write so only dirty chunks are uploaded
   ([`blob_storage`](../blob_storage/), [`architecture`](../architecture/)).

   </details>

3. **Legal requires every keystroke, with its author, to be retained for 7 years, and an audit must be able to prove the history was never altered.**

   <details><summary>What changes</summary>

   The 30-day fine-grained window of 6.3 becomes 7 years: 4.9 PB/year raw, about 1.2 PB/year at 4x
   compression, ~8.6 PB at year 7. Storage is not the hard part (archive tiers at
   ~\$0.004/GB-month are about \$4,800/month per retained year); integrity is. The decision that
   flips is the op log's trust model: each op row stores a hash over the previous row's hash and its
   own content, and the per-document chain heads are periodically signed and appended to a
   Merkle-tree audit log, so any rewrite is detectable ([`security`](../security/) audit log). The
   history compactor may still build revisions but must never fold ops away, and "delete forever"
   from section 9 now yields to legal hold: purge happens by crypto-shredding the document key only
   after the hold and retention expire ([`blob_storage`](../blob_storage/)).

   </details>

4. **Each document is co-edited by 50 AI agents at about 20 ops/s each, alongside a few humans.**

   <details><summary>What changes</summary>

   One doc now carries 1,000 ops/s, against the "few ops/s" that justified one in-memory owner. CPU
   is not the limit (1,000 × 20 µs is 2% of a core); fan-out and intent are. Each op goes to ~50
   receivers, about 50k frames/s for one doc, a quarter of a gateway box's 200k frames/s, and with
   one batch in flight and ~60 ms round trips every batch rebases over ~60 concurrent ops, so agents
   rewriting the same paragraph converge to text nobody intended (6.1: convergence, not meaning).
   The decision that flips is unrestricted character-level co-editing: agents take short section
   leases fenced by epochs (the paragraph-lock row of 6.1, made safe by 6.2's mechanism) or submit
   edits as suggestions, and they subscribe only to their sections' ops. The doc's op log grows by
   86.4M ops/day; its keys are append-only, so every append lands on the doc's last range and
   splitting does not spread the load, but 1,000 appends/s is well within one Raft leader, and
   revision compaction matters
   more than log throughput ([`consensus`](../consensus/), [`networking`](../networking/)).

   </details>

## 15. Real-world references

- **Operational transformation:** Ellis and Gibbs, *Concurrency Control in Groupware Systems*,
  SIGMOD 1989; Sun and Ellis, *Operational Transformation in Real-Time Group Editors*, CSCW 1998.
- **Jupiter:** Nichols, Curtis, Dixon and Lamping, *High-Latency, Low-Bandwidth Windowing in the
  Jupiter Collaboration System*, UIST 1995: the client-server OT protocol behind Google Docs.
- **Google Docs:** Google Drive Blog, *What's different about the new Google Docs*, 2010 (a series
  on collaboration and conflict resolution with OT through the server). Google Wave published an
  OT whitepaper based on the same approach (2009–2010).
- **CRDTs:** Shapiro, Preguiça, Baquero and Zawirski, *Conflict-free Replicated Data Types*, SSS 2011;
  Roh et al., *Replicated abstract data types* (RGA), JPDC 2011.
- **Yjs/YATA:** Nicolaescu et al., *Near Real-Time Peer-to-Peer Shared Editing on Extensible Data
  Types*, GROUP 2016.
- **Automerge:** Kleppmann and Beresford, *A Conflict-Free Replicated JSON Datatype*, IEEE TPDS 2017;
  Kleppmann et al., *Local-first software*, Onward! 2019.
- **Interleaving:** Kleppmann et al., *Interleaving anomalies in collaborative text editors*,
  PaPoC 2019.
- **Rich text:** Litt, Lim, Kleppmann and van Hardenberg, *Peritext: A CRDT for Collaborative Rich
  Text Editing*, CSCW 2022.
- **Figma:** Evan Wallace, *How Figma's multiplayer technology works*, Figma blog, 2019: a central
  server, LWW per property, fractional indexes for ordering, no OT.
- **Microsoft Fluid Framework** (open-sourced 2020): a service that stamps every op with a sequence
  number and broadcasts it, while clients merge distributed data structures locally: the "one
  ordering point" architecture of this doc.

Related designs: [`06-chat-system.md`](06-chat-system.md) (WebSocket gateways and fan-out),
[`11-file-sync.md`](11-file-sync.md) (offline sync and conflicts),
[`05-news-feed.md`](05-news-feed.md) (fan-out trade-offs).
