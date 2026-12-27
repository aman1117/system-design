# Design a Chat System (WhatsApp / Messenger / Slack)

> **Asked at:** Meta (WhatsApp, Messenger), Microsoft (Teams), Slack/Salesforce, Discord, Google, Amazon, Uber (rider-driver chat), Stripe and most consumer companies · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`networking`](../networking/), [`messaging`](../messaging/), [`databases`](../databases/), [`partitioning`](../partitioning/), [`replication`](../replication/), [`consensus`](../consensus/), [`reliability`](../reliability/), [`blob_storage`](../blob_storage/)
> **Prerequisite reading:** real-time communication and scaling WebSockets in [`networking`](../networking/) (run [`networking/ws_fanout.hpp`](../networking/ws_fanout.hpp)), delivery semantics and the outbox in [`messaging`](../messaging/), fencing tokens in [`consensus`](../consensus/), the Discord message-partitioning case study in [`partitioning`](../partitioning/). Offline delivery uses [`07-notification-system.md`](07-notification-system.md).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Chat looks like CRUD with a socket. It isn't: the dominant resource is **concurrent connections**,
the hardest correctness problem is **ordering and exactly-once display over at-least-once
transport**, the hidden cost is **presence**, and the biggest cost decision (keep history on the
server or not) is a product and privacy decision you must surface in the first five minutes.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: 1:1 and groups (max size?), history on server or device, multi-device, E2EE, media, presence/typing/receipts | You ask about retention and E2EE, the two questions that reshape the design |
| 5–10 | Estimates: messages/s, concurrent connections, memory per connection, presence fan-out, storage | You find that connections (memory) and presence, not message QPS, drive capacity |
| 10–15 | Protocol: WebSocket frames (send, ack, deliver, receipt, sync), REST for history; data model keyed by conversation | Client message ids for idempotency, per-conversation sequence numbers, cursor-based sync |
| 15–25 | High-level design: gateways, chat service, sequencer, message store, session registry, push for offline | Stateless logic separated from stateful sockets; persist before ack |
| 25–40 | Deep dives: routing and gateway fleet; ordering and idempotency; offline and multi-device sync; groups, presence and typing | Concrete options, numbers, and failure behaviour |
| 40–45 | Failures (gateway deploy, sequencer failover, region loss), cost, E2EE implications | Reconnect storms, fencing, retention as the main cost lever |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| 1:1 only, or groups? Maximum group size? | Groups of 100 fan out on write; channels of 100,000 (Slack, Discord) must fan out on read |
| Is history stored on the server (Messenger, Slack, Discord) or only until delivered (WhatsApp)? | Petabytes vs tens of gigabytes of text (section 2), and it decides whether server-side search is possible |
| End-to-end encrypted? | The server then routes ciphertext: no server search, no content moderation, client-side fan-out per device |
| Multi-device? | Each device needs its own cursor and its own copy (or keys) |
| Presence, typing, read receipts? | These are most of the traffic; they need different (lossy) guarantees |
| Media? | Media bytes dominate bandwidth and storage; they go through blob storage, not the chat path |

**Functional requirements:** send and receive 1:1 and group messages (text, media references);
per-conversation ordering; delivery to all of a user's devices; history sync on reconnect and on
a new device; delivered/read receipts; typing indicators; online/last-seen presence; push
notification when offline; group membership management.

**Non-functional requirements**

| Property | Target | Reasoning |
|---|---|---|
| Delivery latency | p99 < 500 ms sender-to-recipient (99 of 100 messages) when both online in one region; < 1 s cross-region | Conversation feels live under ~1 s |
| Durability | An acknowledged message is never lost (single tick = persisted) | Users treat the tick as a promise |
| Ordering | Total order **within a conversation**, identical on all devices; no global order | Global order is unnecessary and unscalable |
| Exactly-once *display* | No duplicates, no gaps visible to the user | Transport is at-least-once; dedupe by ids |
| Availability | 99.99% for send/receive | Chat is the product; degraded presence is acceptable |
| Presence/typing | Best effort, seconds stale is fine | Never let them compete with messages for capacity |

**Out of scope:** voice/video calls (signalling would reuse this tier; media goes over WebRTC),
message search (discussed briefly), bots/integrations, spam ML.

## 2. Back-of-the-envelope estimates

Assumptions (the same as the chat example in [`estimation`](../estimation/)): **500 M DAU**,
**40 messages sent** per user per day, average **1.5 recipients** per message (mostly 1:1, some
groups), **30% of DAU online** at peak, peak = **2x** average (chat is less spiky than feeds),
200 B per message (100 B text + metadata), 10% of messages carry media of ~100 KB.

**Messages and deliveries** (a day has 86,400 s)

```math
\frac{500\text{M} \times 40}{86{,}400} = \frac{2\times 10^{10}}{86{,}400} \approx 231\text{k msgs/s avg};\quad \times 2 = 463\text{k/s peak};\quad \times 1.5 = 694\text{k deliveries/s peak}
```

**Receipts:** delivered + read per delivery = 2 × 694 k = **1.39 M receipt frames/s** (before
batching: a read receipt covers "everything up to seq N", so batching cuts it several-fold).

**Presence (the hidden multiplier):** each user goes online/offline ~20 times a day: 500 M × 20 /
86,400 = **116 k transitions/s**. If each is pushed to ~50 online contacts: 116 k × 50 = **5.8 M
presence frames/s on average, ~17x the 347 k message deliveries/s** (231 k × 1.5, also on average).
Section 6.4 fixes this.

**Concurrent connections:** 30% × 500 M = **150 M** WebSockets at peak.

**Connection servers.** With the `ws_fanout.hpp` assumptions (64 GB box, half for connections,
32 KB per connection, 10^6 file descriptors, 70% target): 64 GB is $64 \cdot 2^{20}$ KB, so half of it
holds 1.05 M connections, the descriptors cap that at 10^6, and
$\min(64 \cdot 2^{20} \cdot 0.5/32,\ 10^6) \times 0.7 = 700\text{k}$ connections per box (N+2 = two
spare boxes):

```math
\frac{150\text{M}}{700\text{k}} \approx 215 \text{ boxes};\quad \text{survive a zone loss (3 zones)}: 215 \times \tfrac{3}{2} \approx 322;\quad + \text{N+2 per zone} \approx 330
```

Fan-out CPU check at peak: ~694 k messages + ~700 k batched receipts + ~700 k lazy presence (350 k
on average, x2) + ~300 k typing ≈ 2.4 M frames/s; at 200 k frames/s × 0.7 per box that is ~18 boxes.
**The tier is memory-bound by more than 10x.** The most sensitive assumption is memory per
connection: at the [`estimation`](../estimation/) module's 64 KB and 500 k × 0.6 per box it is ~750
boxes; WhatsApp reported over 2 M connections on one tuned server in 2012, which would make it ~100.
Say this out loud and load-test it.

**Storage**

| Item | Arithmetic | Result |
|---|---|---|
| Text, server-side history | 2×10^10 × 200 B = 4 TB/day; × 365 = 1.46 PB/year; × 3 replicas | **4.38 PB/year** |
| Text, store-and-forward (delete on delivery) | ~231 k/s × 200 B × mean residence ~10 min for the undelivered tail (assume); Little's law: amount present = arrival rate × time each item stays | **~30 GB** resident, plus 30-day undelivered tail |
| Media | 2×10^9 × 100 KB = 200 TB/day; × 365 | **73 PB/year** (blob storage) |
| Session registry | 150 M sessions × ~100 B; ~700 k lookups/s at ~70 k per node | 15 GB, spread over ~10 Redis primaries for the lookups, not for the memory |

**Bandwidth:** text 463 k × 200 B = 93 MB/s = **0.74 Gb/s** at peak (negligible); media upload
200 TB / 86,400 s = 2.3 GB/s = **18.5 Gb/s** average, downloads ~1.5x that, via CDN.

**So what.** (1) Size the real-time tier on **memory per connection**, not QPS. (2) Message
bandwidth is tiny; **media** dominates bytes and goes to [`blob_storage`](../blob_storage/) via
presigned uploads, never through gateways. (3) **Presence** dominates frames unless made lazy.
(4) The **retention model** is a ~10^5 swing in text storage and decides whether you run a
petabyte-scale database at all.

## 3. API design

**Transport:** one WebSocket per device (TLS, `wss://`), framed as protobuf in production (JSON
shown for readability); REST for history, media and conversation management. Mobile clients also
register an APNs/FCM token for offline wake-ups.

**Client → server: send** (the client generates `client_msg_id` once and reuses it on every retry):

```json
{ "type": "send", "client_msg_id": "c1f7b2e0-3a51-4d1e-9a0a-77e2c39b1c02",
  "conv_id": "cv_8812", "body": { "text": "on my way" }, "media": [], "sent_at_client": 1763466000123 }
```

**Server → client: ack** (after the message is durably stored; this is the single tick):

```json
{ "type": "ack", "client_msg_id": "c1f7b2e0-3a51-4d1e-9a0a-77e2c39b1c02",
  "conv_id": "cv_8812", "seq": 1042, "msg_id": "1790012345678901248", "server_ts": 1763466000150 }
```

**Server → client: deliver**, and **client → server: receipt** (cumulative, idempotent):

```json
{ "type": "msg", "conv_id": "cv_8812", "seq": 1042, "msg_id": "1790012345678901248",
  "sender": "u_42", "body": { "text": "on my way" }, "server_ts": 1763466000150 }
{ "type": "receipt", "conv_id": "cv_8812", "kind": "read", "up_to_seq": 1042 }
```

**Sync on (re)connect:** the device presents its cursors; the server replays what it missed.

```json
{ "type": "sync", "device_id": "d_3", "inbox_cursor": "1790012345670000640", "resume_token": "rt_..." }
{ "type": "sync_result", "updates": [ { "conv_id": "cv_8812", "seq": 1041 }, { "conv_id": "cv_8812", "seq": 1042 } ],
  "inbox_cursor": "1790012345678901248", "more": false }
```

**Ephemeral:** `{"type":"typing","conv_id":"cv_8812"}` (rate-limited to 1 per 3 s, never stored),
`{"type":"presence_sub","user_ids":[...]}` (subscribe only to contacts on screen), heartbeat
ping every 30–60 s (mobile networks drop idle NAT mappings silently).

**REST:**

- `GET /v1/conversations/{id}/messages?before_seq=1000&limit=50` → keyset pagination on `seq`
  (stable under concurrent inserts, see [`api_design/pagination.hpp`](../api_design/pagination.hpp)).
- `POST /v1/conversations` `{ "type": "group", "members": [...], "title": "..." }` with an
  `Idempotency-Key`; `POST /v1/conversations/{id}/members`, `DELETE .../members/{user}`.
- `POST /v1/media/uploads` → `{ "media_id", "upload_url" (presigned PUT, 15 min), "max_bytes" }`;
  the client uploads directly to object storage and sends only `media_id` in the message.

**Errors and limits:** `{"type":"error","client_msg_id":...,"code":"RATE_LIMITED","retry_after_ms":2000}`;
per-user token bucket on sends (e.g. 20 msgs/s burst, lower for new accounts), per-conversation
limits for large groups ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)).
A `FORBIDDEN` on send means the user left or was removed from the group.

## 4. Data model and storage choice

**Messages** in a wide-column LSM store (Cassandra/ScyllaDB): the workload is append-heavy
(463 k writes/s), reads are "latest N of one conversation", and there is no cross-row
transaction. The key bounds partition size in the key itself (Discord's lesson, case study in
[`partitioning`](../partitioning/)): `bucket = seq >> 14`, so a partition holds at most 16,384
messages however old or busy the conversation.

```sql
CREATE TABLE messages (
  conv_id    bigint,
  bucket     int,          -- seq >> 14
  seq        bigint,       -- per-conversation, gap-free, assigned by the owner
  owner_epoch bigint static, -- fence: the epoch of the owner allowed to write (section 6.2)
  msg_id     bigint,       -- Snowflake: global uniqueness, time
  sender_id  bigint,
  client_msg_id uuid,      -- dedupe of retries
  body       blob,         -- ciphertext if E2EE
  media_ids  list<bigint>,
  server_ts  timestamp,
  PRIMARY KEY ((conv_id, bucket), seq)
) WITH CLUSTERING ORDER BY (seq DESC);

CREATE TABLE conversations (conv_id bigint PRIMARY KEY, kind text, title text,
  member_count int, last_seq bigint, owner_epoch bigint);

CREATE TABLE members      (conv_id bigint, user_id bigint, role text, joined_seq bigint,
  PRIMARY KEY (conv_id, user_id));
CREATE TABLE user_convs   (user_id bigint, conv_id bigint, last_read_seq bigint,
  last_delivered_seq bigint, muted boolean, PRIMARY KEY (user_id, conv_id));

-- per-user update log (Messenger "Iris"-style), small conversations only. inbox_seq is the
-- message's Snowflake msg_id: time-ordered without a per-user sequencer, but only k-sorted, so a
-- sync reads from (cursor - a few seconds) and the device dedupes by (conv_id, seq)
CREATE TABLE user_inbox   (user_id bigint, inbox_seq bigint, conv_id bigint, seq bigint,
  kind text, PRIMARY KEY (user_id, inbox_seq)) WITH default_time_to_live = 2592000;
```

**Session registry** (Redis cluster, volatile): `sess:{user_id}` → hash `{device_id: gateway_id}`,
written when a device connects and removed by its gateway when the socket closes or misses its
heartbeats (only if the entry still names that gateway). Liveness is kept per *gateway*, not per
session: `gw:{gateway_id}` has a 15 s TTL that the gateway renews every 5 s, and a session whose
gateway has no key counts as offline. That is 66 writes/s for 330 gateways. A 90 s TTL on every
session would need 150 M / 90 s = 1.7 M writes/s, 33 times the ~50 k/s of connects. A restarted
gateway takes a new id, so its old entries never come back to life.

**Presence** in memory in the presence service: `user_id → (status, last_seen)`. **Devices:**
`user_id → [device_id, platform, push_token]`.

**Access patterns**

| Access pattern | Rate (peak) | Store | Key |
|---|---|---|---|
| Append message | 463 k/s | messages | `(conv_id, bucket)`, `seq` |
| Append inbox pointer per recipient (small convs) | ~700 k/s | user_inbox | `user_id`, `inbox_seq` |
| Route a delivery | ~700 k/s | session registry | `sess:{user_id}` |
| Sync after reconnect | ~50 k/s (reconnects) | user_inbox, then messages | `user_id > inbox_cursor` |
| Open conversation (latest 50) | ~200 k/s | messages | `(conv_id, current bucket)` |
| Scroll history | ~50 k/s | messages | `(conv_id, bucket)`, `seq < before` |
| Unread counts | per app open | user_convs + conversations | `last_seq - last_read_seq` |

## 5. High-level design

```mermaid
flowchart LR
    C["Client devices"] --> LB["L4 load balancer<br/>long-lived TCP, TLS"]
    LB --> GW["Gateway fleet<br/>WebSockets only"]
    GW --> CS["Chat service<br/>stateless"]
    CS --> SQ["Conversation owner<br/>sequencer, by conv_id hash"]
    SQ --> MS[("Message store<br/>conv_id, bucket, seq")]
    SQ --> IB[("User inbox log")]
    CS --> SR[("Session registry<br/>user to gateways")]
    CS -->|"deliver to online devices"| GW
    CS --> K["Kafka: message events"]
    K --> PN["Push notification service"]
    PN --> APNS["APNs / FCM"]
    K --> AN["Search indexer, analytics,<br/>abuse signals"]
    GW --> PR["Presence service"]
    C -->|"presigned upload"| OBJ[("Object storage")]
    OBJ --> CDN["CDN for media download"]
    CS --> GS["Group service<br/>membership"]
```

- **Gateways** hold sockets, terminate TLS, authenticate, heartbeat, and forward frames. They
  hold no business state, so they can be deployed, drained and replaced freely.
- **Chat service** validates membership, rate-limits, forwards to the conversation owner, and
  routes deliveries using the session registry.
- **Conversation owner (sequencer)**: for each conversation exactly one owner (chosen by
  consistent hashing on `conv_id`, holding a lease) assigns the next `seq`, writes the message
  and inbox pointers, then returns. Section 6.2.
- **Kafka** decouples slow side effects (push notifications, indexing, analytics) from the
  delivery path ([`messaging`](../messaging/)).

```mermaid
sequenceDiagram
    participant A as Alice device
    participant GA as Gateway A
    participant CS as Chat service
    participant O as Conv owner
    participant DB as Message store
    participant SR as Session registry
    participant GB as Gateway B
    participant B as Bob device
    participant PN as Push service
    A->>GA: send client_msg_id c1, conv cv_8812
    GA->>CS: forward with user u_alice
    CS->>O: append, fencing epoch 7
    O->>O: dedupe c1, assign seq 1042
    O->>DB: write message and inbox pointers, quorum
    DB-->>O: ok
    O-->>CS: seq 1042
    CS-->>GA: ack c1 seq 1042
    GA-->>A: single tick
    CS->>SR: lookup sessions of u_bob
    alt Bob online
        CS->>GB: deliver cv_8812 seq 1042
        GB->>B: msg seq 1042
        B-->>GB: receipt delivered up_to_seq 1042
        GB->>CS: receipt
        CS->>GA: delivered up_to 1042
        GA-->>A: double tick
    else Bob offline
        CS->>PN: notify u_bob via Kafka
        PN->>B: APNs or FCM wake-up, no message body if E2EE
    end
```

**Reconnect and sync.** A device that reconnects (new gateway, possibly another region) sends
`sync` with its `inbox_cursor`. The chat service reads `user_inbox` after the cursor, fetches the
referenced messages in batches and streams them in order; the device dedupes by `(conv_id, seq)`
and detects gaps (seq 1040 then 1042 means fetch 1041). The cursor moves only after the device
acknowledges, so a crash mid-sync replays, never skips.

```mermaid
sequenceDiagram
    participant D as Device
    participant G as Any gateway
    participant CS as Chat service
    participant IB as User inbox log
    participant MS as Message store
    participant SR as Session registry
    D->>G: connect with resume token, jittered backoff
    G->>CS: sync u_bob device d_3 with its inbox cursor
    CS->>IB: read inbox_seq from cursor minus 5 s, limit 500
    IB-->>CS: pointers conv and seq
    CS->>MS: multi-get messages by conv and seq
    MS-->>CS: messages
    CS-->>D: batch of updates, more false
    D->>D: dedupe, detect gaps, render
    D->>CS: ack new inbox cursor, the newest msg_id applied
    CS->>SR: register device d_3 on gateway G, live while key gw G is renewed
```

## 6. Deep dives

### 6.1 The connection tier: routing a message to the right socket

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Single server per conversation (sticky) | All members of a conversation connect to the same box | No routing | Impossible for users in many conversations; hot boxes | Toy systems |
| **Session registry + direct RPC** | `user_id → gateway_ids` in Redis; chat service calls the gateway | One hop, exact; registry is small (15 GB) | Registry writes on every connect and disconnect (~50 k/s); entries of a crashed gateway look live until its key expires (≤ 15 s) | 1:1 and small groups |
| Pub/sub topic per user | Gateway subscribes to `user:{id}` on a broker (Redis pub/sub, NATS) | Simple fan-out, no registry | 150 M topics; broker becomes the bottleneck and SPOF | Mid scale |
| **Topic per conversation, gateways subscribe** | A gateway subscribes to a channel when its first local member connects; publish sends one copy per subscribed gateway | Large channels cost one copy per gateway, not per member | Subscription churn; per-channel state | Large groups and channels (Slack, Discord) |

A 1:1 chat has one recipient, online 30% of the time: 0.3 copies per message. In general, a given
gateway hosts none of $g$ recipients, each online with probability $p$ and spread over $S$ gateways,
with chance $(1 - p/S)^g$, so it gets a copy with chance one minus that. Adding this up over all $S$
gateways gives the average number of copies, $E[\text{copies}]$ (`ws_fanout.hpp`):

```math
E[\text{copies}] = S\left(1 - \left(1 - \tfrac{p}{S}\right)^{g}\right) \le \min(p\,g,\ S)
```

With $S = 330$ and $p = 0.3$: a 1:1 chat ($g = 1$) costs ~0.3 copies, a 100-member group ($g = 99$)
~28, a 1,000-member group ~197, a 100,000-member channel ~330 (every gateway). The simple limit on the
right is a good estimate at both ends, but not in the middle: for 1,000 members it says 300, because it
ignores that several members often share a gateway. **Choice:** registry + direct RPC for
conversations under ~1,000 members; conversation topics with gateway subscriptions above that, with
per-gateway batching every ~100–200 ms for huge channels (Discord's Manifold groups sends per
destination node, the same idea; see the [`networking`](../networking/) case study).

**Deploys are the hard part.** A gateway holding 700 k sockets that restarts triggers 700 k
reconnects. The [`networking`](../networking/) `reconnect_storm` model shows the stakes: with
lockstep 1 s retries, half of the 50 k clients were back after 55 s and all after 109 s, with 2.5 M
handshake attempts (everyone knocks in the same 0.1 s, so only 500 get in per round:
$50{,}000 + 49{,}500 + \dots + 500 = 2.5$ M). With exponential backoff and full jitter (after the
$k$-th failure wait a random time between 0 and $2^k$ s, at most 60 s), half were back after 5.1 s and
all after 60 s, with 16x fewer attempts. So: drain gateways gradually (close ~1% of sockets per
second with a "reconnect elsewhere" frame), jitter every reconnect, make resume cheap (resume token +
inbox cursor, no full sync), and keep TLS handshake headroom (~2x the drain rate).

### 6.2 Ordering and idempotency: who assigns the sequence number

**The problem.** Two members send at the same moment; every device must show the same order, and
a retried send must not appear twice. Client clocks skew by seconds and server clocks by
milliseconds; neither gives a total order.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Client timestamps | Sort by `sent_at_client` | Free | Skewed clocks reorder; devices disagree | Never as the order (fine as a display hint) |
| Server timestamps / Snowflake ids | Sort by time-ordered id from any server | No coordination; unique | Only k-sorted: two servers ms apart can invert; no gap detection | Global ids, not per-conversation order |
| DB conditional increment (Cassandra LWT, SQL row lock) | `UPDATE conversations SET last_seq = last_seq + 1` atomically per message | Simple, correct | Paxos/lock round trips per message (~4 RTT for LWT); contention in busy groups | Low volume |
| **Single owner per conversation with a lease** | Consistent hashing picks an owner; it holds `last_seq` in memory, assigns seq, writes with its fencing epoch | One in-memory increment; gap-free seq lets clients detect loss | Owner failover must be fenced; hot conversations on one owner | Default |
| Kafka partition offset as order | Key by `conv_id`; the partition offset orders messages | Ordering and durability from the log | Offsets are per partition, not per conversation (not gap-free); consumer hop adds latency | When the log is already the system of record |

**Choice:** single owner with lease and fencing ([`consensus`](../consensus/), `lock.hpp`). The
owner for `cv_8812` holds a lease with epoch 7. On each send it: (1) checks a small LRU of recent
`client_msg_id → seq` (a retry replays the original ack, the idempotency-key pattern from
[`api_design/idempotency.hpp`](../api_design/idempotency.hpp)); (2) assigns `seq = last_seq + 1`;
(3) writes the message with a conditional on the partition's `owner_epoch ≤ 7` (a stale owner
from epoch 6, e.g. after a GC pause, is rejected instead of writing a different message as seq
1042); (4) acks. A new owner bumps `owner_epoch` (in the current bucket **and** the next one, see
below), then reads `last_seq` from the store (the
highest persisted seq). A seq whose write times out is retried with the **same** seq (or filled
with a no-op placeholder before moving on), never skipped, so seqs stay gap-free and a client's
gap really means a missed message.

**The fence has a gap at bucket rollover.** `owner_epoch` is a static column, so it lives per
`(conv_id, bucket)` partition, and seq 16,384 opens a partition whose epoch is still empty. A
zombie owner (epoch 6) that reaches the rollover first would find no fence and write there. Close
it in two places: (1) before its first write into a new bucket, the owner initialises that
bucket's epoch with a conditional write (`UPDATE messages SET owner_epoch = 7 WHERE conv_id = ?
AND bucket = ? IF owner_epoch = null`; if the row already holds its own epoch it proceeds, if a
higher one it is fenced and stops); (2) a new owner bumps the epoch in the current bucket and in the next one before
serving, so a zombie still in the old bucket finds the next bucket already fenced when it rolls
over. Initialisation is one extra conditional write per 16,384 messages, negligible.

**What the fence costs.** The conditional must be enforced by the store, not by the owner's
clock. In a leader-per-partition store (DynamoDB-style conditional put, a Raft-replicated KV) it
is one ordinary conditional write. In Cassandra it is a lightweight transaction on the static
`owner_epoch` column: Paxos, ~4 round trips, a few ms in-region and several times the write
cost of a plain quorum write, though uncontended because only the owner writes. If that is too
expensive at 463 k msgs/s, the common compromise is lease timing: the old owner stops acking a
safety margin before its lease ends and the new owner waits out the old lease plus the
clock-drift bound, accepting that a pause longer than the margin can still double-assign a seq
(detectable: two `msg_id`s for one seq). Say which one you chose and why.

**Throughput:** one owner process can assign hundreds of thousands of seqs/s in memory, so even
the busiest conversation (a 100 k-member channel at ~100 msgs/s) is far from the limit; the
store write (~2–5 ms quorum, more with an LWT fence) is the latency. Ordering is only per
conversation, which is what users perceive; there is no cross-conversation order to maintain.

### 6.3 Delivery guarantees, offline users and multi-device sync

**The contract.** Persist, then ack (single tick). Deliver at-least-once to every device.
Devices dedupe by `(conv_id, seq)` and detect gaps. Result: exactly-once *display* on top of
at-least-once *transport*, the same decomposition as "exactly-once = at-least-once +
idempotency" in [`messaging`](../messaging/).

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Store-and-forward** | Keep a message only until every recipient device has fetched it, then delete; history lives on devices | Tiny server storage; strong privacy story | New devices need history transferred from an existing device; no server search | WhatsApp-style, E2EE |
| **Server-side history** | Messages kept indefinitely; any device syncs from the server | Seamless multi-device, search, compliance export | Petabytes of storage; a breach exposes history | Slack, Discord, Messenger historically |
| Hybrid with retention | Server history for N days or per workspace policy | Cost and compliance knobs | Policy complexity | Enterprise chat |

**Per-user inbox log vs per-conversation cursors.** With a per-user, ordered inbox
(Messenger's Iris was described as "a totally ordered queue of messaging updates" with
per-destination pointers), a device needs **one cursor** for everything: sync is one range read.
A strictly total per-user order would need a per-user sequencer; keying the inbox by the
message's time-ordered `msg_id` avoids it, at the price of reading a few seconds before the
cursor and deduping (section 4).
It costs one pointer write per recipient (bounded for small groups). For large channels,
writing 100 k pointers per message is the fan-out-on-write problem again, so devices instead keep
per-channel `last_seen_seq` and fetch on open (fan-out on read). **Choice:** inbox log for 1:1
and groups below ~1,000 members, per-conversation cursors above.

**Receipts** are monotone: "read up to 1042" never goes backwards, so store them as max-registers
(`last_read_seq = max(old, new)`), a CRDT that merges correctly under duplicates and reordering,
because max does not care about order or repetition: max(a, b) = max(b, a) and max(a, a) = a
(the same pointwise-max merge as `GCounter` in [`replication/crdt.hpp`](../replication/crdt.hpp)).
A group "read by all" indicator is `min(last_read_seq)` over members, computed on demand for
groups and not shown for big channels.

**Offline.** No session in the registry → publish to Kafka → the push service sends an
APNs/FCM notification ([`07-notification-system.md`](07-notification-system.md)), collapsed per
conversation. Push is a wake-up hint, not delivery: the app wakes, connects, syncs. With E2EE the
push payload is either empty ("new message") or encrypted for the device.

**Multi-device.** Each device has its own inbox cursor and its own session. Sent messages are
also delivered to the sender's other devices (they are recipients of their own message). With
E2EE, the sender's client encrypts once per recipient device (WhatsApp's 2021 multi-device
design calls this client fan-out), so the server routes N ciphertexts.

### 6.4 Groups, presence and typing: the traffic you didn't plan for

**Group fan-out.** A 256-member group message costs 256 inbox pointers + ~77 online deliveries
(p = 0.3). Cap group size for fan-out-on-write groups (and say what happens above: switch to the
channel model). Membership changes must be ordered with messages: write a system message
("Bob added Carol", with its own seq) so every device applies the change at the same point.
With E2EE, that system message is also the key-management point, and the two directions differ:

- **Removal rotates.** When a member leaves or is removed, every remaining sender discards its
  sender key and distributes a fresh one pairwise to the remaining members (the WhatsApp security
  whitepaper: all participants "clear their Sender Key and start over"), so the removed device
  cannot read anything sent after the removal. Cost: in a 256-member group with ~3 devices each,
  each of the ~255 members that sends again pays 254 × 3 ≈ 760 pairwise encryptions for its new key.
  All at once that is 255 × 760 ≈ 194,000, growing with the square of the group, so rotate lazily (on
  each sender's next send).
- **Addition distributes, it does not rotate.** Existing members send their *current* sender-key
  state to the new member's devices over pairwise sessions. The chain key only ratchets forward
  (each key is a one-way hash of the one before), so the newcomer can decrypt from the join point
  on, not earlier messages.
- **State the history policy.** "New members see messages from `joined_seq` on" is what the
  ratchet gives you for free and what `members.joined_seq` enforces on a server-history product.
  Showing pre-join history to a newcomer in an E2EE group needs an explicit re-share by an existing
  device, a product decision (and a privacy one for the people who wrote those messages).

**Presence.**

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Eager broadcast | On every status change, push to all online contacts | Always fresh | 116 k transitions/s × 50 = 5.8 M frames/s (~17x messages) | Small apps |
| **Lazy subscription** | Clients subscribe to presence only for contacts currently on screen (chat open, contact list visible); TTL'd subscriptions | ~10–20x fewer frames; scales with attention, not graph size | Slightly stale when opening a chat (fetch once on open) | Default |
| Pull on open | Fetch "last seen" when opening a conversation; no push | Cheapest | No live updates | Huge contact lists, large channels |
| Approximate counts | "~1.2k online" via sampling or sketches ([`probabilistic`](../probabilistic/)) | Constant cost | Not per-user | Large channels |

A user's liveness comes from **heartbeats** to the gateway (every 30–60 s) with a grace period, not
TCP close: mobile clients disappear without FIN. Debounce flaps: a user who backgrounds the app for
5 s should not generate two transitions. With lazy subscription at ~3 interested viewers per
transition: 116 k × 3 ≈ **350 k frames/s**, a ~17x reduction: about one presence frame per delivered
message.

**Typing indicators**: never persisted, never retried, sent at most once per 3 s per user per
conversation, dropped first under load ([`reliability`](../reliability/) load shedding with
priorities: messages > receipts > presence > typing).

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x connections (1.5 B) | ~3,300 gateways; registry churn; handshake rate during deploys | Reduce memory per connection (smaller buffers, TLS session resumption, custom event loop); more connections per box is the biggest lever |
| 10x messages | Store write rate 4.6 M/s; compaction load | More store nodes; compress bodies; time-window compaction for append-only data |
| Mega-channels (1 M members) | Every gateway receives every message; read receipts meaningless | Fan-out tree (relay tier), batching, rate limit per channel, disable receipts/typing |
| Global users | Cross-region latency for conversations spanning continents | Multi-region below |

**Multi-region.** Users connect to the nearest region (GSLB/anycast). Each conversation has a
**home region** (where its owner runs); sends from other regions are forwarded to it (one
cross-region hop, ~70–150 ms intercontinental RTT), and deliveries go back through the
recipients' regions. This keeps a single sequencer per conversation (no multi-leader ordering
conflicts). Region failure: owners' leases expire and conversations re-home to a surviving region
after the store's replicated `last_seq` is read; messages acknowledged but not yet replicated
cross-region are at risk (RPO = replication lag), unless sends ack only after a cross-region
quorum, which costs one more RTT. State the choice.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Gateway crash | LB health checks; socket drops; its `gw:` key expires (≤ 15 s) | Clients reconnect with jitter to another gateway, resume with cursor; all sessions of the dead gateway count as offline, so push takes over | Seconds of reconnect; no loss (persisted before ack) |
| Gateway fleet deploy | Planned | Gradual drain (~1%/s), "reconnect elsewhere" frame, handshake headroom | Invisible if paced |
| Conversation owner dies | Lease expiry | New owner after lease timeout (~5–10 s), reads `last_seq`, fencing epoch rejects zombie writes | Sends to those conversations stall for seconds; client retries with same `client_msg_id` |
| Message store node/replica loss | Quorum errors | RF 3, quorum writes; hinted handoff and repair ([`replication`](../replication/)) | None |
| Session registry down | Errors | Treat recipients as offline: send push, devices sync on next foreground; never broadcast to all gateways. A shard that comes back empty is refilled by the gateways from their open sockets, paced over ~10 min (≤ 250 k writes/s) | Delivery via push and sync, seconds slower |
| Push provider outage | Error rate per provider | Retry with backoff, collapse; messages are still stored | Offline users notified late |
| Reconnect storm after network blip | Handshake rate spike | Jittered backoff, server "retry-after", admission control on handshakes | Slower reconnection, no meltdown |
| Hot conversation (viral group) | Per-owner QPS | Move owner to dedicated capacity; batch deliveries; rate-limit senders | Slight latency in that group |
| Region loss | Probes, GSLB | Fail over connections; re-home conversations | Reconnect + possible loss of last ~seconds if async |

## 9. Security, privacy and abuse

- **End-to-end encryption.** With the Signal Protocol (pairwise sessions; Sender Keys for
  groups) the server stores and routes ciphertext only. Consequences you must state: no
  server-side search (search runs on the device), no server content moderation (abuse handling
  relies on user reports, which include decrypted messages, and on metadata signals), push
  payloads carry no plaintext, new-device history must come from another device or an encrypted
  backup, and removing a member rotates every remaining sender's group key, while adding one only
  distributes the current keys to the newcomer (section 6.4).
- **Metadata** (who talks to whom, when) is still sensitive: minimize retention of logs and
  session data, encrypt at rest, restrict access.
- **Authentication:** short-lived tokens on connect, re-validated on reconnect; device
  registration with per-device keys; revoke a device by invalidating its sessions.
- **Abuse:** per-user and per-new-account send limits, forward-count limits on viral messages
  (WhatsApp limits forwarding of frequently forwarded messages), spam detection on metadata
  (fan-out rate, report rate), block lists enforced at the chat service.
- **Media:** presigned, single-key, short-expiry upload URLs; media encrypted client-side with a
  per-file key sent inside the (encrypted) message; scan unencrypted media for malware.

## 10. Observability and SLOs

| SLI | SLO | Measurement |
|---|---|---|
| Send success | 99.99% of sends acked within 2 s | Server-side ack timing + client telemetry |
| End-to-end delivery latency | p99 < 500 ms same-region | **Canary pairs**: synthetic accounts in each region messaging each other every few seconds |
| Message loss | 0 gaps not repaired within 60 s | Client gap-detection counter reported via telemetry |
| Connection success | 99.9% of connects within 3 s | Gateway handshake metrics |
| Push delivery | p95 < 10 s from send to provider accept | Push service metrics |

Dashboards: concurrent connections per gateway and memory per connection, handshake rate, registry
hit/miss, owner lease churn, store write p99, Kafka lag for push, frames/s by type (messages vs
receipts vs presence vs typing: watch the ratio). Burn-rate alerts (errors now ÷ errors the SLO
allows) on send success and delivery latency ([`observability`](../observability/)).

## 11. Cost

Assumptions (approximate, labelled): gateway box 64 GB / 16 vCPU **\$600/month**; stateless box
**\$500/month**; storage node with 8 TB NVMe, filled to 4 TB of data **\$1,500/month**; object
storage **\$0.023/GB-month** (S3 Standard list price, [`blob_storage`](../blob_storage/));
CDN/egress **~\$0.02/GB** at volume.

| Item | Arithmetic | \$/month |
|---|---|---|
| Gateways | 330 × \$600 | 198,000 |
| Chat service, owners, presence, registry | ~200 boxes × \$500 | 100,000 |
| Message store, server-side history, end of year 1 | 4.38 PB / 4 TB = 1,095 nodes; ~2x compression → ~550 × \$1,500 | 825,000 |
| Message store, store-and-forward | resident data ~tens of GB; ~30 nodes for throughput × \$1,500 | 45,000 |
| Media storage, end of year 1 (if kept) | 73,000 TB × \$23/TB | 1,679,000 |
| Media download egress | 200 TB/day × 1.5 × 30 = 9 PB × \$0.02/GB | 180,000 |
| Push notifications | APNs/FCM have no per-message fee | 0 |

**The lever is retention, not servers.** Server-side history plus kept media costs ~\$2.5 M/month
after one year and grows linearly every year; store-and-forward with media expiring after
download (and a 30-day undelivered limit) costs a small fraction. Next levers: tier old media to
infrequent-access storage (\$0.0125 vs \$0.023), compress text, and raise connections per gateway.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | 1:1 and group messages over WebSockets, offline push | Ordering, receipts, multi-device, presence; asks group size limits | Asks about retention and E2EE first because they decide storage, search, moderation and multi-device design; separates must-deliver from best-effort traffic |
| Data & storage | Messages table keyed by conversation | `(conv_id, bucket)` key with bounded partitions; per-user inbox log; registry with liveness per gateway, not per session | Chooses store-and-forward vs server history explicitly with cost and privacy consequences; data lifecycle (retention, deletion, legal hold) designed in |
| Scaling | "Add WebSocket servers behind a load balancer" | Sizes gateways by memory per connection; registry vs channel subscriptions by group size | Derives copies-per-message, identifies presence as ~17x message traffic and fixes it; plans the reconnect storm as a capacity event |
| Failure handling | Retries | Persist-before-ack, client dedupe, gap detection, owner failover | Fencing epochs against zombie owners, priority shedding (messages > receipts > presence > typing), per-region conversation homing with a stated RPO |
| Cost / operability | Not discussed | Machine counts | Shows retention dominates cost; gateways deployable daily without user-visible impact; canary-pair latency SLO |
| Evolution | — | Adding media and groups | Path to E2EE and multi-device without a rewrite; channels of 1 M members via relay tier |

**Principal-only insights for this problem**

1. **Retention is the architecture.** Store-and-forward vs server-side history changes storage by
   orders of magnitude, makes server search possible or impossible, defines the breach blast
   radius, and dictates how new devices get history. It is a product, legal and privacy decision
   that you surface and get made, not a database choice you make silently.
2. **Presence and receipts, not messages, are the load.** Eager presence is ~17x message
   deliveries at these assumptions. Make it attention-driven (subscribe to what is on screen),
   batch receipts as cumulative watermarks, and give the classes of traffic different
   guarantees and shed order.
3. **Design the gateway to be boring and disposable.** Everything stateful (sequence, history,
   cursors) lives behind it, so a deploy or crash is a jittered reconnect plus a cheap resume.
   Teams that put business logic in the socket tier lose the ability to deploy it.
4. **Order only where users can see it.** Per-conversation gap-free sequences from a fenced
   single owner give identical order on every device and loss detection for free; global order
   or vector clocks buy nothing users perceive.
5. **E2EE is a one-way door.** It moves fan-out to clients (per-device encryption), removes
   server-side search, moderation and rich push previews, and makes group membership a key
   management problem. Retrofitting it into a server-history product took Messenger years;
   decide early, and if not now, keep the seams (opaque bodies, per-device delivery) in place.

## 13. Common mistakes and red flags

- Sizing the WebSocket tier on messages/s instead of concurrent connections and memory.
- Ordering by client timestamps, or claiming a global order across conversations.
- Acking before persisting ("the message is in memory on the gateway").
- No `client_msg_id`: every mobile retry duplicates a message.
- Business logic and state inside gateways; deploys then drop messages.
- Fixed-interval reconnects (lockstep storm) after a gateway restart.
- Treating push notifications as the delivery mechanism rather than a wake-up.
- Eager presence broadcast to every contact; typing indicators persisted or retried.
- Ignoring E2EE and then proposing server-side search and moderation of message content.
- One unbounded partition per conversation (a 10-year-old busy group becomes a hot, huge partition).

## 14. Follow-up questions

1. **How does a brand-new device get the last year of history?**

   <details><summary>Answer</summary>

   With server-side history: sync from the message store by conversation, newest first, lazily
   paging older history on scroll (don't download a year on login). With store-and-forward/E2EE:
   the server has nothing to give; an existing device encrypts a history bundle, uploads it to
   blob storage, and sends the key over an E2EE message to the new device (WhatsApp's
   multi-device design describes this), or the user restores from an encrypted backup.

   </details>

2. **A user is in 5,000 conversations. What happens on reconnect after a week offline?**

   <details><summary>Answer</summary>

   The inbox log after their cursor may hold tens of thousands of pointers; sync returns the
   most recent N per conversation plus "you have more" markers, prioritizing conversations
   with unread messages, and the client fetches older pages on demand. If the inbox TTL (30 days)
   was exceeded, fall back to per-conversation sync using `last_seq - last_read_seq`. Throttle
   sync per user so returning users don't spike the store.

   </details>

3. **Two devices of the same user mark different messages read. Which wins?**

   <details><summary>Answer</summary>

   Neither needs to: read state is `last_read_seq`, a max-register. Each device sends its value;
   the server keeps `max(old, new)` and fans the new value to the user's other devices so they
   clear badges. Max is commutative, associative and idempotent, so any delivery order converges.

   </details>

4. **How would you implement message edit and delete-for-everyone?**

   <details><summary>Answer</summary>

   As new messages in the same conversation sequence: `{type: edit, target_seq: 1042, body}` or
   `{type: delete, target_seq: 1042}` with their own seq. Every device applies them in order, so
   all converge; the server may also rewrite or tombstone the stored row. With E2EE the server
   can't verify content, so clients enforce rules (only the sender, within a time limit).

   </details>

5. **Design typing indicators for a 50,000-member channel.**

   <details><summary>Answer</summary>

   Don't send per-user typing events to 50 k members. Aggregate per channel per gateway: "3
   people are typing" computed by the channel owner every ~2 s from a TTL set of typers, sent
   only to members who have the channel open (lazy subscription). Or disable typing above a
   size threshold, which is what most products do.

   </details>

6. **Your p99 delivery latency doubled after moving the message store to a new cluster. Debug.**

   <details><summary>Answer</summary>

   Delivery waits for persist-before-ack, so check store write p99 first: compaction backlog,
   quorum including a slow or remote replica, larger partitions (bucket size wrong), GC pauses.
   Then the owner: lease churn or cold `last_seq` caches after migration. Compare canary-pair
   latency by region to see whether it is global or one zone. A write p99 tail is often one
   slow replica in the quorum; fix that node rather than lowering consistency.

   </details>

7. **Can you use Kafka as the message store?**

   <details><summary>Answer</summary>

   As the ordered, durable append log, yes (key by `conv_id`, ack after `acks=all` with
   `min.insync.replicas=2`), but you still need random-access history ("latest 50 of cv_8812")
   and per-conversation sequence numbers, which a partition offset doesn't give (many
   conversations share a partition). Typical design: messages written to the store, events to
   Kafka for side effects; or Kafka first with a consumer materializing into the store, accepting
   one more hop of latency.

   </details>

8. **How do you deliver a message to a user connected in a different region?**

   <details><summary>Answer</summary>

   The session registry is regional; the chat service in the conversation's home region looks
   up the recipient's home/connected region (a small global directory) and forwards the delivery
   to that region's chat service, which uses its local registry. One cross-region hop. If the
   remote region is unreachable, the message is stored and the recipient syncs on reconnect.

   </details>

9. **A celebrity's broadcast channel has 2 M subscribers. Same architecture?**

    <details><summary>Answer</summary>

    Treat it as one-to-many publishing, closer to a feed than chat: no per-member inbox writes,
    no read receipts, members fetch on open (fan-out on read) and online viewers get a
    batched push through a relay tree (one copy per gateway, then local writes). Comments, if any,
    are rate-limited and sampled. Copies per message are bounded by gateways (~330), not members.

    </details>

### Variants to practice

1. **Enterprise customers require server-side search over 7 years of history and legal hold: nothing
   under hold may be deleted, even by "delete for everyone".**

   <details><summary>What changes</summary>

   The retention choice of section 6.3 is forced to server-side history (4.38 PB/year of text with
   replicas, section 2) plus an inverted index on the order of the text itself, partitioned by
   workspace, because every query is scoped to one workspace and per-tenant shards make holds and
   exports single-shard ([`search_geo`](../search_geo/) sections 6–7). The indexer consumes the
   Kafka message events, so search lags delivery by seconds and never sits on the send path. "Delete
   for everyone" becomes a visibility change for users while the held copy stays in a compliance
   store, and user erasure requests are reconciled with holds by policy, not by ad hoc code paths.
   This requirement and end-to-end encryption are mutually exclusive for the same workspace: name
   the trade and let the tenant choose.

   </details>

2. **Most conversations span two continents (a global workforce), and cross-region delivery must be
   p99 < 300 ms instead of < 1 s.**

   <details><summary>What changes</summary>

   Section 7 forwards every send to the conversation's home region and back through the recipient's
   region; with the home in a third region that is two intercontinental one-way legs (each roughly
   half of a 70–150 ms RTT) plus the quorum write: at 150 ms RTT, 2 × 75 + 5 ms already use 155 of
   the 300 ms, and the tails compound. Place the owner in one participant's region, so a send costs
   one intercontinental leg plus a local quorum write, and move ownership when the active
   participants change: the old owner releases its lease, the new owner bumps `owner_epoch` (current
   and next bucket) and reads `last_seq`, exactly the failover of section 6.2
   ([`consensus`](../consensus/) section 13). Handover needs hysteresis, or a conversation that
   alternates between continents thrashes. Acknowledging only after a cross-region quorum, the RPO 0
   option of section 7, now competes for the same 300 ms and stays off by default.

   </details>

3. **Disappearing messages: each message must be erased from servers 7 days after it is sent, and from
   devices 1 hour after it is read.**

   <details><summary>What changes</summary>

   Retention becomes per message, and the cheap form is a TTL set at write time (7 days), which the
   LSM store expires during compaction: group data by write-time window so whole SSTables drop,
   instead of issuing 463k explicit deletes/s whose tombstones would sit in every
   `(conv_id, bucket)` partition read ([`storage_engines`](../storage_engines/) section 7).
   Read-relative expiry cannot be enforced by the server: it is a device-side timer that starts when
   that device displays the message, so the guarantee is only as strong as the client, and the
   product must say so (a screenshot defeats it). Backups, search indexes, push payloads and the
   `user_inbox` log of section 4 must carry the same TTL, or the message survives somewhere else.
   With store-and-forward the server copy is already gone on delivery, so the requirement lands
   mostly on devices.

   </details>

4. **Messages are end-to-end encrypted with multi-device, in groups of up to 1,000, and a new device
   must still see past history.**

   <details><summary>What changes</summary>

   The server stores and routes ciphertext only, so section 6.3's server-side search and content
   moderation go away, and push payloads are empty or encrypted per device. Pairwise encryption to
   every recipient device would turn one message to a 1,000-member group with ~3 devices each into
   ~3,000 ciphertexts; sender keys (Signal's group scheme, used by WhatsApp) encrypt each message
   once and distribute a sender key pairwise only on membership changes, the system message of
   section 6.4: a removal makes every remaining sender rotate (with ~3,000 devices, each sender's
   next message first pays ~3,000 pairwise encryptions of its new key), an addition only sends the
   current keys to the newcomer, who reads from the join point on. History for a new device can no longer come from
   server plaintext: the old device transfers it directly, or history lives in an encrypted backup
   under a key the user holds, which brings back the account-recovery problem. Ordering, fan-out and
   delivery work exactly as before, and sequence numbers, receipts and membership are metadata the
   operator still sees: say so ([`security`](../security/) section 11).

   </details>

## 15. Real-world references

- **WhatsApp, connections per server.** WhatsApp blog, *1 million is so 2011*, 2012: over 2
  million concurrent TCP connections on one FreeBSD/Erlang server. Also Rick Reed's Erlang
  Factory talks on scaling WhatsApp (2012, 2014).
- **WhatsApp multi-device (2021).** Engineering at Meta, *How WhatsApp enables multi-device
  capability*, 2021: each device has its own identity key; the sending client encrypts and
  transmits a message once per device (client fan-out); messages are not stored on the server
  after delivery; groups keep the Signal Protocol's Sender Keys; history for a new device is
  transferred as an encrypted blob whose key is sent end to end.
- **WhatsApp encryption.** *WhatsApp Encryption Overview* (technical white paper, first published
  2016): the Signal Protocol for pairwise sessions, Sender Keys for groups, encrypted media with
  per-file keys.
- **Facebook Messenger, Iris (2014).** Engineering at Meta, *Building Mobile-First
  Infrastructure for Messenger*, 2014: Iris, a totally ordered queue of messaging updates per
  user with separate pointers for the device and for long-term storage, built on MySQL with
  semi-sync replication and flash; the new sync protocol cut non-media data usage by about 40%.
- **Facebook Messages on HBase (2010).** Facebook Engineering, *The Underlying Technology of
  Messages*, 2010: the choice of HBase for the unified messages store.
- **Discord.** *How Discord Stores Billions of Messages* (2017) and *How Discord Stores Trillions
  of Messages* (2023): `(channel_id, bucket)` partitions, the move from Cassandra to ScyllaDB and
  request-coalescing data services; *How Discord Scaled Elixir to 5,000,000 Concurrent Users*
  (2017): per-node fan-out batching (Manifold). Case studies in [`partitioning`](../partitioning/)
  and [`networking`](../networking/).
- **Slack.** Slack Engineering, *Real-time Messaging*, 2023: gateway servers hold WebSockets and
  subscribe to channel servers (consistent hashing) for their users' channels; presence servers
  track who is online.
