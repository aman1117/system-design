# Messaging: queues, logs and delivery guarantees you can prove

Large systems are held together by messages: a checkout publishing `OrderPlaced`, a job queue
resizing photos, a change stream feeding a search index. Here you build the machinery from scratch:
an SQS-like work queue with visibility timeouts and a DLQ; a Kafka-like partitioned log with
segments, retention, compaction, Kafka's own murmur2 partitioner, an idempotent producer, and
replication with an ISR, a high watermark, `acks` and leader epochs; a consumer-group coordinator
with three assignors; Kafka-style transactions with zombie fencing; and the transactional outbox
with polling and CDC relays and an inbox. `messaging_check.cpp` then tests, over thousands of random
crashes, which configurations lose data, which duplicate it and which do neither. (Random tests can
show that a guarantee is broken, but not that it always holds. The proofs are the short arguments in
the text, such as "the new leader comes from the ISR, so it has everything below the high
watermark".) No Kafka client, no broker, no outside library: you see every line.

> **Prerequisite:** [`../storage_engines/`](../storage_engines/) (logs, segments, compaction),
> [`../partitioning/`](../partitioning/) (hashing keys), [`../replication/`](../replication/)
> (leaders and quorums; the ISR is a dynamic quorum), [`../databases/`](../databases/)
> (transactions, for the outbox), [`../estimation/`](../estimation/) (arrival rates, queueing).
> **Used by:** [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md)
> (the whole module), [`07-notification-system`](../interviews/07-notification-system.md),
> [`06-chat-system`](../interviews/06-chat-system.md),
> [`05-news-feed`](../interviews/05-news-feed.md),
> [`09-web-crawler`](../interviews/09-web-crawler.md),
> [`18-ad-click-aggregator`](../interviews/18-ad-click-aggregator.md),
> [`19-job-scheduler`](../interviews/19-job-scheduler.md),
> [`17-payment-system`](../interviews/17-payment-system.md),
> [`23-stock-exchange`](../interviews/23-stock-exchange.md),
> [`28-ci-cd-platform`](../interviews/28-ci-cd-platform.md). Next:
> [`../stream_processing/`](../stream_processing/), which consumes these logs.

<!-- maths -->
> **Maths for this module:** [Rates: amount, time and rate](https://github.com/aman1117/math/blob/main/units/README.md#rates-amount-time-and-rate) (throughput) · [Backlogs: queues as water tanks](https://github.com/aman1117/math/blob/main/queueing/README.md#backlogs-queues-as-water-tanks) (lag) · [Little's law](https://github.com/aman1117/math/blob/main/queueing/README.md#littles-law) (messages in flight) · [Commutative, associative, idempotent](https://github.com/aman1117/math/blob/main/sets_orders/README.md#commutative-associative-idempotent) (at-least-once delivery) · [Monotone sequences and limits](https://github.com/aman1117/math/blob/main/sequences_sums/README.md#monotone-sequences-and-limits) (offsets) · [Ratios and amplification](https://github.com/aman1117/math/blob/main/units/README.md#ratios-and-amplification) (fan-out and replication) · [The Poisson process](https://github.com/aman1117/math/blob/main/stochastic/README.md#the-poisson-process) (random arrivals). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#messaging).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `work_queue.hpp` | **SQS-like queue**: `send` (with delay), `receive` (lend for a visibility timeout), `delete_message` with the latest receipt only, `change_visibility`, receive counts, **DLQ** after `max_receives`, `backoff()`; `simulate_workers()` (crashes, poison messages, short timeouts), `simulate_backlog()` (FIFO vs LIFO drain); **queue semantics on a log**: `OffsetTracker::ack()` (commit the lowest incomplete offset) and `simulate_parallel_partition()` (a worker pool on one partition, crashes). |
| `log_broker.hpp` | **The log**: `murmur2()`/`partition_for()` (bit-exact with Kafka's partitioner), `PartitionLog` (segments + offset index, retention, compaction, tombstones, leader-epoch cache), `divergence_offset()` (KIP-101 truncation), `simulate_retries()` (**idempotent producer**), `ReplicatedPartition` (fetch, **ISR**, **high watermark**, `acks`, `min.insync.replicas`, clean/unclean election, disk loss), `simulate_failures()`. |
| `consumer_group.hpp` | Range, round-robin and sticky assignors + `min_moves_bruteforce()`; `GroupCoordinator` (heartbeats, generations, fenced commits); `simulate_consumption()` (at-least/at-most-once with crashes, per-key order); `simulate_lag()`. |
| `transactions.hpp` | **Kafka transactions**: COMMIT/ABORT markers, last stable offset, `read_committed`, coordinator with producer epochs, offsets inside the transaction; `run_pipeline()` under crashes, `zombie_scenario()`. |
| `outbox.hpp` | **Dual write vs transactional outbox**: a transactional `Database` with a WAL, both dual-write orders, `PollingRelay`, `CdcRelay` (WAL tailing, like Debezium), `InboxConsumer` (dedupe), `simulate_outbox()` with crash injection. |
| `crash.hpp` | The simulated crash that the last two share: `maybe_crash()` kills the process at a random point, `run_until_done()` restarts it. |
| `sizing.hpp` | Models: `partitions_needed()`, `size_cluster()`, `batching_throughput()`, `simulate_linger()`, `e2e_latency_samples()`. |
| `messaging_check.cpp` | **54 checks** in ~1 s against brute force, formulas and invariants, with negative controls (acks=1, unclean election, at-most-once, keyless keys, dual write, no inbox, no transactions, no idempotence, short visibility timeout, committing the highest acked offset, retention that never deletes the active segment). |
| `kafka_visual.cpp` | Terminal walkthrough: keyed appends, commits, a consumer dying, rebalance and redelivery, then LEO/HW/ISR and an acks=1 write lost. |
| `make_figures.cpp` -> `images/` | The 9 figures below, from the simulations (~2 s). |

Each header holds all the code of its topic. Six of them have a small program with the same name that
shows the code at work: `work_queue.cpp`, `log_broker.cpp`, `consumer_group.cpp`, `transactions.cpp`,
`outbox.cpp` and `sizing.cpp`.

### Suggested order

1. Read sections 1–3, run `./run messaging/work_queue`, read `WorkQueue::receive`.
2. Read sections 4–5; run `./run messaging/kafka_visual`, Enter through steps 1–4.
3. Read sections 6–8; run `./run messaging/consumer_group`.
4. Read sections 9–10; finish the visual (steps 5–6); run `./run messaging/log_broker`.
5. Read section 11 with `./run messaging/transactions`, section 12 with `./run messaging/outbox`.
6. Run `./run messaging/messaging_check`, then the "break it" exercises (section 22).
7. Read sections 13–17 with `./run messaging/sizing` open.
8. Read the case studies (18) and the principal lens (19); answer the questions (21) out loud.

Redraw the pictures with `./run messaging/make_figures`. Run the commands from the repo root. The
first run of a program compiles it; after that each one takes a second or two at most. Everything is
standard C++20 plus the small library in [`../common/`](../common/), and deterministic: the seeds are
fixed, so you get the numbers quoted here.

---

## 1. Why asynchronous messaging: decoupling, buffering, load leveling

**The problem.** A checkout calls payment, inventory, email, analytics and loyalty synchronously.
Each is up 99.9% of the time, and the checkout needs all five at the same moment. If they fail
independently, multiply: $0.999^5 \approx 0.995$, so the checkout is up 99.5% of the time. Down 0.5%
of a month's 720 hours is 3.6 hours of failed checkouts; one service alone is down for 43 minutes.
(If the failures overlap, the total is smaller, but a checkout can never beat its worst dependency:
99.9%.) The slowest dependency sets the latency, and on Black Friday the email provider's rate limit
becomes your checkout's rate limit.

**The mechanism.** Put a durable buffer between producers and consumers. The checkout commits
the order and publishes one `OrderPlaced` event; email, analytics and loyalty consume it at
their own pace.

| Property | What it buys | Number to remember |
|---|---|---|
| **Temporal decoupling** | consumers may be down, deploying or slow | write-path availability = the broker's, not every consumer's |
| **Load leveling** | a burst becomes a backlog instead of an outage | backlog = (arrival − capacity) × duration |
| **Fan-out** | one event, many independent readers | N consumer groups cost N × read bandwidth, no producer change |

**The numbers.** During an outage nothing leaves the queue, so the backlog is simply events per
second × seconds of outage. At 2,000 events/s, a 10-minute consumer outage leaves
$2{,}000 \times 600 = 1{,}200{,}000$ events (1.2 GB at 1 KB) to hold, and to drain at a rate *above*
arrival. Section 7 shows why that margin, not the backlog size, decides whether you recover in
minutes or hours.

**The trade-offs.** Downstream becomes **eventually consistent**; failures turn silent (lag, not
500s) so you need lag monitoring and DLQs; ordering and duplicates become your problem (sections
5, 8, 10–12); debugging needs trace context in message headers
([`../observability/`](../observability/)).

**When not to use it.** When the caller needs the result to continue (authorization, search),
when a cron job or a polled table would do, or to "decouple" two functions one team deploys
together. A queue between services is a contract you will maintain for years.

## 2. Three shapes: queue, pub/sub and log

There are three distinct abstractions under the word "messaging", and most design mistakes come
from picking the wrong one.

| Shape | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Work queue** (SQS, RabbitMQ queue, Redis list) | competing consumers; each message goes to one consumer and is **deleted** when acked | simple; per-message ack and retry; scale consumers freely | no replay; no ordering across consumers; one logical reader | background jobs, task distribution (resize, send email) |
| **Pub/sub** (SNS, RabbitMQ fanout exchange, Google Pub/Sub topic with subscriptions) | the broker **copies** each message into every subscription; each subscription is a queue | fan-out without the producer knowing the readers | a new subscriber sees only new messages; copies cost storage | notifications to several independent systems |
| **Log** (Kafka, Kinesis, Pulsar, Redis Streams) | an append-only, **retained**, partitioned sequence; readers track their own **offset** | replay; many readers at no extra write cost; ordering per partition; the log is a source of truth | parallelism capped by partitions; head-of-line blocking per partition; per-message retry is awkward | event streams, CDC, analytics, event sourcing, stream processing |

```mermaid
flowchart TB
    subgraph Q["Work queue"]
        QP["Producer"] --> QQ["Queue"]
        QQ -->|"msg 1"| QW1["Worker A"]
        QQ -->|"msg 2"| QW2["Worker B"]
    end
    subgraph PS["Pub/sub"]
        PP["Producer"] --> PT["Topic"]
        PT --> PS1["Subscription: email"]
        PT --> PS2["Subscription: audit"]
    end
    subgraph LG["Log"]
        LP["Producer"] --> LL["Partition 0: 0 1 2 3 4 5"]
        LL -->|"offset 5"| LC1["Group billing"]
        LL -->|"offset 2"| LC2["Group analytics"]
    end
```

The deep difference is **who owns the read position**. A queue tracks every message's state
(available, in flight, deleted), so it can retry, delay and prioritize each one. A log just stores
bytes and each consumer owns one integer per partition, so it scales to many readers and replays
by resetting that integer.

**When not to use a log:** jobs with individual retry schedules, priorities or very different
durations; one slow message blocks its partition (section 13). **When not to use a queue:**
anything you may want to replay or read with a second independent consumer next year.

## 3. Queue semantics: ack, visibility timeout, redelivery, DLQ

**The problem.** A worker receives "charge order 17" and dies halfway. Delete on receive and the
charge is lost; never delete and two workers charge twice. The broker cannot know whether the
worker finished.

**The mechanism: lend, don't give.** `work_queue.hpp` implements the *visibility timeout*: a
receive hides the message until a deadline instead of removing it.

```cpp
// work_queue.hpp, WorkQueue::receive
            if (max_receives && m->receive_count >= *max_receives) {
                move_to_dlq(*m, now);  // the redrive policy
                continue;
            }
            ++m->receive_count;
            m->receipt = "r" + std::to_string(++receipts_);
            m->visible_at = now + timeout.value_or(visibility_timeout);  // lent out, not removed
```

The worker deletes with the receipt of *its* receive. If it crashes or stalls, the deadline
passes and the message reappears: **at-least-once by construction**. A stale receipt (from a
worker whose lease expired) deletes nothing. From `./run messaging/work_queue` (30 s timeout, 10 s
delay on the email, at most 3 receives):

```text
t=0  receive -> [('resize photo 17', 1)]
t=5  receive -> [] (the photo is in flight, the email is delayed)
t=31 receive -> [('send welcome email', 1), ('resize photo 17', 2)] (visibility timeout expired: redelivered)
     delete email -> True
t=62 receive -> [('resize photo 17', 3)]
t=93 receive -> []
t=124 receive -> []
     DLQ now holds: ['resize photo 17']
```

**Poison messages and the DLQ.** A message that always fails would be retried forever. The
redrive policy caps it at `max_receives` attempts and parks it. `simulate_workers` with 200 jobs,
4 workers, 10% of jobs crashing and two poison messages: 198 processed, the DLQ holds exactly
`job-7` and `job-42`, 29 messages worked on more than once. Over 10 seeds with 15% crashes the
check finds every message processed or dead-lettered, each poison message after exactly 4 tries.

**Choosing the timeout.** Shorter than the processing time and two workers run the same message
*concurrently*: with ~5 s jobs, 11 overlaps at a 3 s timeout, 0 at 30 s (the check: 62 vs 0 over
5 seeds). Longer than needed and a crashed worker's message waits the whole timeout. Use roughly
the p99.9 processing time, and for long jobs a heartbeat that calls `change_visibility`. On a
known failure, set the visibility to a backoff delay (`backoff()`: exponential with full jitter,
[`../reliability/`](../reliability/)) and the queue becomes a retry scheduler.

**Delay and priority.** `send(body, now, delay)` hides a new message for `delay` seconds (SQS
`DelaySeconds`, up to 15 minutes). Priority is usually separate queues polled high-first, capped
against starvation. Many tenants sharing one queue need the same care: a single FIFO serves whoever
enqueues most, so one tenant's bulk import delays everyone; give each tenant (or hash bucket of
tenants) its own queue and poll them with deficit round robin ([`../reliability/`](../reliability/)
section 6: quiet tenants keep 100% of their throughput next to a 40x flooder, versus about 23%
behind a shared FIFO).

**SQS facts.** Standard queues: at-least-once, best-effort order. FIFO queues: ordered per
*message group ID*, sends deduplicated by ID within a 5-minute interval. Visibility timeout 30 s
by default (max 12 hours); retention 4 days by default (1 minute to 14 days).

**When not to use a work queue:** you need replay or several independent readers (use a log),
or strict global order at high throughput (one FIFO group is a serial bottleneck).

## 4. The log: topics, partitions, offsets, segments, retention, compaction

**The problem.** A queue forgets consumed messages, but analytics wants yesterday's events, a new
search index wants *all* products, and a bug fix needs the last 6 hours reprocessed. You want
messages kept cheaply, with every reader moving at its own pace.

**The mechanism.** A **topic** is split into **partitions**; each is an append-only **log** where
every record gets the next integer **offset**, never modified in place. `PartitionLog` in
`log_broker.hpp`: `append()` writes to the **active segment** and rolls a new one past
`segment_bytes` or `segment_ms` (Kafka keeps a file per segment plus a sparse offset index; ours
does a binary search in the sorted `offsets` of a segment, which is what the index is for).
`read(offset, max_records, upto)` never returns past `upto` (the high watermark, section 9), and
reading below the log start throws `OffsetOutOfRange` (the consumer must reset:
`auto.offset.reset`). **Offsets are never reused:** retention and compaction leave gaps, never a
different record at an old offset (checked over 30 random logs).

**Retention** deletes *whole segments*, oldest first, whose *newest* record is older than
`retention.ms` (7 days by default), or while the rest of the log still exceeds `retention.bytes`.
It cannot delete part of a segment, so a segment whose newest record is fresh keeps all its old
records too. The active segment closes only when an append finds it past `segment.bytes` (1 GiB by
default) or older than `segment.ms` (also 7 days by default, measured from its first record); the
`segment.ms` roll happens on a write, never on a timer (retention rolling an expired active
segment, below, is the one exception). Two cases follow:

- **A trickle of writes** (the common case for low-volume topics) keeps refreshing the active
  segment's newest timestamp, so its first record survives until the segment rolls at `segment.ms`
  and then for another `retention.ms`: about `segment.ms` + `retention.ms` = **14 days**, not 7
  (plus up to `log.retention.check.interval.ms`, 5 minutes).
- **A partition that goes fully idle** has an active segment whose newest record ages too. Kafka's
  retention does not exempt it: once every record in it is past `retention.ms` and the high
  watermark covers it, `UnifiedLog.deleteSegments` rolls a fresh empty active segment at the log
  end offset and deletes the old one, so the data goes after ~7 days.

`enforce_retention()` does both (an expired active segment is rolled, then deleted; size retention
never takes the active segment), and `append()` rolls on `segment_ms`. `record_lifetime()` measures
it hourly: the first record lives **7.0 days** if the partition then goes idle and **14.0 days**
under one write per hour; the "never delete the active segment" rule (negative control) keeps the
idle record forever. That matters for erasure promises (GDPR): if you tell users "your events are
gone 7 days after they are written", the worst case is the trickle, so lower `segment.ms` on that
topic (say 1 day, so the bound becomes ~8 days, at the price of more, smaller files) and shorten
`retention.ms` to fit, or use tombstones on a compacted topic.

**Compaction** (`cleanup.policy=compact`) keeps only the latest record per key:

```cpp
// log_broker.hpp, PartitionLog::compact: every segment except the last, active one
        for (auto s = segments.begin(); s != active; ++s)
            for (const Record& r : s->records) latest[r.key] = r.offset;
        ...
                const bool superseded = latest[r.key] != r.offset;
                const bool expired_tombstone = !r.value && r.timestamp < now - delete_retention_ms;
                if (superseded || expired_tombstone) ++removed;
                else kept.push_back(r);
```

A record without a value is a **tombstone** ("key deleted"), kept for `delete.retention.ms` (1 day
by default) so slow consumers see the delete. The check replays 40 random compacted logs (400
writes, 10% tombstones, 15,277 records removed in total) against a brute-force "last value per key"
map: equal every time. A compacted topic is a **table**: replay it and you rebuild the state of
every key. Kafka keeps consumer-group offsets in one (`__consumer_offsets`), Kafka Streams backs
state stores with compacted changelogs, and CDC topics are often compacted (Debezium keys each
change by primary key, so the compacted topic is a replica of the table).

**Why a log is fast:** sequential appends, recent reads from the page cache, `sendfile`
zero-copy, compressed **batches** end to end (section 15).

**When not to use a log:** per-message deletes (GDPR erasure in a 7-day topic needs tombstones on
a compacted topic or crypto-shredding) or work items that need individual ack, retry or priority.

## 5. Partitioning and ordering: the key is the design

**The problem.** One partition is one leader's log read by one consumer per group: it caps
throughput. Many partitions scale, but then order only holds within a partition. If
`PaymentCaptured` overtakes `OrderPlaced` for one order, the ledger breaks.

**The mechanism.** The producer hashes the key to a partition, so a key's records land in one
partition in send order. `log_broker.hpp` reimplements Kafka's default partitioner,
`toPositive(murmur2(keyBytes)) % numPartitions`, and the check confirms it against the six test
vectors in Kafka's own `UtilsTest` (`murmur2("21") = -973932308`, ...; 0 mismatches), so
`partition_for("user-42", 6)` is the partition a Java producer would pick. 12,000 keys over 12
partitions: the fullest partition gets 1,027 keys where the average is 1,000 (max/mean 1.027). Pure
chance moves a partition by about 30 keys (3%), so this is as even as random. Retries can still
reorder a partition unless the producer is idempotent (section 10).

| Key | Ordering you get | Risk |
|---|---|---|
| `order_id` | per order | cross-order operations unordered |
| `user_id` | per user (feeds, chat) | a celebrity or bot is a **hot partition** |
| `tenant_id` | per tenant | one big tenant = one hot partition |
| none | none (Kafka's sticky partitioner fills one batch, then switches) | best balance |

The check's negative control sprays records over random partitions: in 6 runs with three consumers,
3,435 first deliveries come out of order for their key, versus 0 with key hashing.

**Changing the partition count remaps keys.** On 100,000 keys, 12 -> 13 partitions moves 92.3% of
them, 12 -> 24 moves 49.9%. Why so many? A key stays only if its hash leaves the same remainder when
divided by 12 and by 13. The pair of remainders repeats every $12 \times 13 = 156$ hash values, and
the two are equal for just 12 of those (0 to 11). So only $12/156 = 1/13 \approx 0.077$ of the keys
stay. (Going to 24, a key stays if its remainder by 24 is below 12, which is half of the cases.)
Across the change a key's old and new records sit in different partitions, so order breaks and
compacted topics hold the key twice. Kafka never moves existing data when partitions are added;
teams over-provision up front (section 16) or migrate to a new topic.

**Hot keys.** A key with 10% of traffic gives its partition at least 10% whatever the count.
Salt it (`user_id#k`) and re-sequence downstream, give it its own topic, or aggregate upstream.

**When not to rely on partition order:** cross-key invariants ("debit A before credit B" in
different partitions). Key by the invariant (the transfer id) or enforce it in a database
transaction.

## 6. Consumer groups and rebalancing

**The problem.** Twelve partitions, consumer processes that come and go (deploys, autoscaling,
crashes): every partition must have exactly one live owner, and ownership must move without
losing or double-owning a partition.

**The mechanism.** A **group coordinator** (a broker) tracks members by heartbeat. A join, a leave
or silence longer than `session.timeout.ms` (45 s by default since Kafka 3.0, KIP-735; 10 s before)
triggers a **rebalance**: the generation id increments and an assignor computes a new assignment.
`GroupCoordinator` does that and **fences** commits by generation:

```cpp
// consumer_group.hpp, GroupCoordinator::commit
    bool commit(const std::string& member, int member_generation, const TopicPartition& tp, i64 offset) {
        if (member_generation != generation || !last_heartbeat.contains(member)) return false;
        committed[tp] = offset;
        return true;
    }
```

An expelled consumer (GC pause, stuck call) cannot overwrite the new owner's progress (Kafka:
`ILLEGAL_GENERATION`; see the check and `kafka_visual.cpp` step 3). `max.poll.interval.ms` (5
minutes by default) separately expels a consumer that heartbeats but stops calling `poll()`.

**Assignors.** Which partition goes to whom is a pluggable strategy. Measured by
`./run messaging/consumer_group`:

| Assignor | How | 2 topics x 6 partitions, 5 members | 24 partitions: c4 joins / c1 leaves (partitions moved) | Use when |
|---|---|---|---|---|
| range | per topic, contiguous ranges; first members get the remainder | [4, 2, 2, 2, 2]: member 0 gets the extra partition of *every* topic | 10 / 10 (minimum possible 4 / 5) | co-partitioned joins (P3 of topic A with P3 of topic B on one consumer) |
| round-robin | all partitions dealt like cards | [3, 3, 2, 2, 2] | 16 / 19 | balance across many topics, stateless consumers |
| sticky | balanced *and* keeps existing ownership | [3, 3, 2, 2, 2] | **4 / 5** (the minimum) | stateful consumers, caches, anything expensive to move |

The check compares `sticky_assign` with `min_moves_bruteforce` (which tries every way to hand out
the ceil quotas) over 60 random groups and 240 membership changes: sticky always moves exactly
the minimum; range moved 603 partitions more than necessary in total, round-robin 1,543 more.

![Partitions moved per membership change](images/rebalance_moves.svg)

**What to look at:** a group of 24 partitions growing from 1 to 12 consumers and shrinking back,
one member at a time. Sticky (green) sits exactly on the dotted brute-force minimum: 12 partitions
when going 1 -> 2 (half must move), then 8, 6, 4 and down to 2 per change, 98 moves in total.
Range moves 217 and round-robin 376: round-robin reshuffles most partitions (12–21)
on every change because one new member shifts the whole deal. Every moved partition is a pause,
a lost local cache, and possibly a state store to rebuild.

**Eager vs cooperative.** The classic *eager* protocol revokes *all* partitions at every
rebalance: a stop-the-world pause even if one partition moves. **Cooperative** rebalancing
(KIP-429, `CooperativeStickyAssignor`) revokes only the partitions that move. **Static membership**
(KIP-345, `group.instance.id`) lets a restarting member rejoin within the session timeout without
any rebalance, which matters for rolling deploys. The newer protocol (KIP-848, generally available
for consumers in Kafka 4.0) moves assignment to the broker and makes rebalances incremental. A group
never uses more members than partitions: the 13th consumer of 12 partitions idles (section 7).

## 7. Consumer lag, backpressure and the insurmountable backlog

**The problem.** A consumer slower than its producers doesn't fail; it falls behind, silently,
until its data is hours old or deleted by retention before it was read.

**Lag** is `log end offset − committed offset` per partition, or better the age of the oldest
unconsumed record. Take 12 partitions with 1,000 msg/s each, and consumers that can process 2,500
msg/s. A consumer with 4 partitions gets 4,000 msg/s, so it falls behind by 1,500 messages every
second. A consumer with capacity to spare counts as 0, not as a negative number: it cannot help the
others. The lag of the group grows by the sum over its consumers $c$:

```math
\text{lag growth per second} = \sum_{c} \max\big(0,\ \lambda \cdot n_c - \mu\big)
```

Here $\lambda$ is the arrival rate of one partition, $n_c$ is how many partitions consumer $c$ owns,
and $\mu$ is what one consumer can process per second. `simulate_lag` matches it within 0.17%: 3
consumers own 4 partitions each and fall behind $3 \times 1{,}500$ msg/s (270,450 messages after
60 s); 4 consumers 120,200; 5 consumers 60,100 (two own 3 partitions); 6 or more keep up.

![Consumer lag vs group size, and after a crash](images/consumer_lag.svg)

**What to look at:** left, lag grows linearly whenever a consumer owns more than it can serve; 12
and 16 consumers equal 6 (flat), since a partition is never split. Right, one consumer dies at t =
20 s. With 8 consumers and a 10 s session timeout its 2 partitions stall until the timeout (lag
peaks at 20,000). Then both go to the same survivor, which has only 2,500 − 2,000 = 500 msg/s to
spare: 20,000 / 500 = 40 s, so the lag is gone at t = 70 s. The free capacity of the other six does
not help. With the 45 s default the peak is 90,000 and lag is still 62,450 at t = 120 s. With 6
consumers the 5 survivors can never catch up (110,100 and growing). Plan consumers N+1 like any
tier.

**Backpressure.** Log consumers *pull*, so a slow consumer slows only itself and the broker
absorbs the difference on disk, up to retention. Push systems need explicit flow control (RabbitMQ
prefetch via `basic.qos`, credits, a bounded buffer answering 429, see
[`../reliability/`](../reliability/)). Autoscale on lag in seconds, not CPU: a consumer blocked on a
slow database has low CPU and huge lag.

**The insurmountable backlog.** A 60 s stop at 100 msg/s leaves 6,000 messages. New ones keep
arriving during the recovery, so the backlog shrinks only at the *spare* capacity. If the consumers
can process 110 msg/s, only 10 msg/s are spare, so the drain takes 6,000 / 10 = 600 s: ten minutes
for a one-minute stop. With $\lambda$ for arrivals and $\mu$ for capacity (both in msg/s), call
$(\mu - \lambda)/\lambda$ the **headroom**, here 10%:

```math
T_{\text{drain}} = \frac{\text{backlog}}{\mu - \lambda} = \frac{\text{length of the outage}}{\text{headroom}} = \frac{60\text{ s}}{0.1} = 600\text{ s}
```

![Backlog after an outage](images/backlog.svg)

**What to look at:** left, the same outage drains in 589 s at 10% headroom, 235 s at 25%, 117 s at
50%, 58 s at 100% (formula 600, 240, 120, 60; the simulation stops the clock when one second of
arrivals is left). Right, the share served within a 30 s SLA: FIFO serves the stale backlog first,
so everything arriving during the drain is late too (30% on time at 5% headroom, 64% at 10%); LIFO
serves fresh work first and stays at 94–96% at every headroom while the backlog waits or expires.
For latency-sensitive work: prefer fresh messages, shed stale ones, keep real headroom (the AWS case
study, section 18).

**When lag is fine:** batch consumers (a lake loader every 15 minutes) are meant to lag; alert on
lag against each consumer's freshness SLO, not one global threshold.

## 8. Delivery semantics: at-most-once, at-least-once, "exactly-once"

**The problem.** A consumer applies an effect and records progress (commits the offset, deletes
the message). A crash can fall between the two; the order you choose decides the failure mode.

| Order | Crash in between | Guarantee | Cost per crash, committing every $k$ records |
|---|---|---|---|
| commit, then process | committed but never processed | **at-most-once** | $(k-1)/2$ lost on average |
| process, then commit | processed, not committed: redelivered | **at-least-once** | $(k+1)/2$ duplicates on average |
| atomic, or dedupe | nothing | **exactly-once effects** | a transaction or a dedupe lookup |

The averages, for $k = 10$: the crash comes after 1, 2, ... or 10 uncommitted records, each equally
likely, and all of these are repeated: on average $(1 + 2 + \dots + 10)/10 = 5.5$, in general
$(k+1)/2$. If the offset was committed first, the records *not reached* are lost: 9, 8, ... or 0 of
them, on average 4.5, in general $(k-1)/2$.

![Duplicates and losses per crash vs commit interval](images/commit_interval.svg)

**What to look at:** left, duplicates per crash track $(k+1)/2$: 1.0 committing every record, 6.0
at $k = 10$, 48.5 at $k = 100$ (model 1, 5.5, 50.5; ~85 crashes per point). Right, at-most-once
loses about $(k-1)/2$ per crash (4.0 at 10, 52.3 at 100): the same knob, the opposite failure.
With auto-commit (`auto.commit.interval.ms`, 5 s by default), $k$ is 5 seconds of records: at
2,000 msg/s a crash redelivers about 5,000 messages.

In the check, 12 groups of 3 consumers with random crashes (64 in total) lose 0 messages
at-least-once and deliver 492 duplicates; at-most-once loses 123. That is 7.7 duplicates per crash,
more than 5.5, because each consumer owns two partitions and a crash repeats the uncommitted tail of
both (a poll reads 5 records per partition, so the other one adds 0 or 5). Per-key order holds for
first deliveries: a replay repeats a suffix of a partition, never jumps ahead.

**"Exactly-once" = at-least-once + idempotence.** A lossy network cannot deliver exactly once (a
lost ack is indistinguishable from a lost message), so systems deliver *exactly-once effects*:

| Technique | How | Works when |
|---|---|---|
| naturally idempotent effect | `SET status='shipped'`, upsert, full-document `PUT` | the effect is an assignment, not an increment |
| dedupe by message id | an **inbox** table written in the effect's transaction (`InboxConsumer`) | the effect lives in a transactional store you own |
| conditional write | `UPDATE ... WHERE version = 7` | you have per-entity versions |
| idempotency key downstream | Stripe-style `Idempotency-Key` ([`../api_design/`](../api_design/)) | the API supports it |
| transactional output + offsets | Kafka transactions (section 11) | input and output both in Kafka |

Deduplicating by (partition, offset) turns the check's 492 duplicates into exactly 1,500 effects
per run. **When not to bother:** naturally idempotent effects, or where a rare duplicate is
harmless (a sampled analytics counter).

## 9. Replication: ISR, acks, min.insync.replicas, high watermark, leader epochs

**The problem.** A broker or its disk dies. You need two promises: an **acknowledged write is
never lost**, and a **consumer never sees a record that later disappears**.

**The mechanism.** Each partition has a leader and followers (replication factor RF, typically 3,
across racks or zones). Followers *pull* from the leader, which tracks each follower's **log end
offset** (LEO). The **in-sync replica set (ISR)** is the leader plus every follower fully caught up
within `replica.lag.time.max.ms` (30 s by default in recent versions). The **high watermark (HW)**
is the smallest LEO in the ISR: everything below it is on every in-sync replica, and consumers
read only below it.

```cpp
// log_broker.hpp, ReplicatedPartition
    Produced produce(const std::string& value, Acks acks) {
        ...
        if (acks == Acks::All && std::ssize(isr) < config.min_isr) return {Status::NotEnoughReplicas, {}};
        const i64 offset = leader_log().append({}, value, now, epoch);
        ...
        if (acks != Acks::All) return {Status::Acked, offset};
        pending.push_back({offset, value});  // acked later, when the HW passes `offset`
        return {Status::Pending, offset};
    }

    void advance_hw() {
        Replica& l = replicas[*leader];
        l.hw = std::max(l.hw, smallest_isr_leo());
    }
```

The ISR is a **dynamic quorum**: rather than a fixed majority (Raft,
[`../consensus/`](../consensus/)), the leader waits for whoever is in sync and evicts a slow
follower after the lag timeout. While the ISR is full (RF = 3), a committed record is on all three
replicas and survives losing any two, where a 3-node majority quorum guarantees only one; but the
ISR can shrink to the leader alone, and then the guarantee is only as strong as
`min.insync.replicas` (committed data survives losing `min.insync.replicas − 1` replicas).

| `acks` | The leader replies when | Can an acknowledged write be lost? |
|---|---|---|
| `0` | never | yes: the producer doesn't know it arrived |
| `1` | the leader appended it | yes: leader dies before any follower fetched it |
| `all` | every ISR member has it (HW passed it); refused with `NOT_ENOUGH_REPLICAS` if ISR < `min.insync.replicas` | not with clean elections, unless `min.insync.replicas` copies are destroyed, or every ISR member loses power before the OS flushes (the fine print below) |

```mermaid
sequenceDiagram
    participant P as Producer
    participant L as Leader B0
    participant F1 as Follower B1
    participant F2 as Follower B2
    P->>L: Produce d, acks=all
    L->>L: append at offset 3, LEO 4
    F1->>L: Fetch from offset 3
    L-->>F1: record d
    F2->>L: Fetch from offset 3
    L-->>F2: record d
    F1->>L: Fetch from offset 4, so the leader learns LEO 4
    F2->>L: Fetch from offset 4
    L->>L: HW = min LEO over ISR = 4
    L-->>P: ack offset 3
    Note over L,F2: consumers may now read offset 3
```

**Elections.** The controller picks the new leader *from the ISR* (clean), so it has everything
below the HW. With no live ISR member the partition goes **offline** unless
`unclean.leader.election.enable=true` (false by default since 0.11), which elects any live replica
and silently drops what it lacks: the availability-vs-durability switch, per topic.

**Leader epochs.** A returning replica may hold records the new leader never had and must
truncate them. Kafka once truncated to the follower's own HW, which propagates lazily, and certain
double failures lost committed records or diverged replicas. KIP-101 tags each record with the
leader's epoch; the follower asks "where does my last epoch end in your log?"
(`OffsetsForLeaderEpoch`) and truncates there. `divergence_offset()` implements it; the check
audits 360 truncations from random failure histories against a brute-force scan: 360/360 agree.

![Acknowledged writes lost vs acks configuration](images/acks_loss.svg)

**What to look at:** 200 random 600 ms histories on 3 replicas (one produce per ms, followers
fetch with probability 0.6 per ms, a 10 ms lag limit, roughly one crash per 100 ms, restarts after
5–60 ms). Left: acks=0 loses 1,264 acknowledged writes per 100,000, acks=1 570, **acks=all 0** with
either `min.insync.replicas`; unclean election brings losses back (767 and 231). Right, the price:
`min.insync.replicas=2` refuses 5.2% of produce attempts while the ISR is short, versus 0.7%
(offline time only) with 1. The check also verifies that the committed prefix never changes under
clean elections, and that it does under unclean ones.

**Why min.insync.replicas = 2 if acks=all already loses nothing?** Crashes keep their disks; a
*lost disk* does not. The check builds the case: followers stall, the ISR shrinks to the leader,
which acknowledges 5 acks=all writes alone (min.insync=1); then its disk dies, it returns empty as
the only ISR member and is elected: **5 of 5 acknowledged writes lost**. With min.insync=2 those
writes are refused and nothing acknowledged is lost. Hence the standard durable configuration,
**RF 3, min.insync.replicas 2, acks=all, unclean election off**: it survives one broker or zone
loss without data loss *and* keeps accepting writes. Since Kafka 3.0 producers default to
`acks=all` with idempotence (KIP-679; a config-validation bug left idempotence off by default in
3.0.0 and 3.1.0, fixed in 3.0.1, 3.1.1 and 3.2.0, so check the client version).

**The controller** that runs elections and owns the ISR was ZooKeeper-based; since KIP-500 it is a
Raft metadata quorum inside Kafka (**KRaft**), and Kafka 4.0 removed ZooKeeper. Consensus sits
under the data path without being on it.

**When not to use acks=all:** high-volume telemetry where a few lost records in a broker crash
are acceptable and producer p99 matters (section 15 measures it; Netflix's case in section 18).

**The fine print: acks=all is not fsync.** A Kafka broker appends to the OS page cache and
acknowledges once every in-sync follower has *fetched* the record; by default nothing calls
`fsync` (the broker's `log.flush.interval.messages` and the topic's `flush.messages` default to
`Long.MAX_VALUE`, and Kafka's documentation recommends relying on replication plus the OS's
background flush). "Acknowledged" therefore means "in the memory of every ISR member", and
this section's simulation, where crashed brokers keep their disks and fail independently,
quietly assumes the replicas never lose power *together*. If all ISR members lose power before
the OS writes back (Linux flushes dirty pages after about 30 s by default), acknowledged
writes are gone. The defences, in order of cost:

- **Make the failure need a bigger disaster.** Set `broker.rack` to the availability zone so the
  replica assignment puts each partition's replicas in different racks or zones; then losing
  every ISR copy at once takes a multi-zone power event, not one rack's.
- **Flush on the topics that must survive anyway.** `flush.messages=1` (or a small `flush.ms`)
  forces an `fsync` per write or interval, which costs from tens of microseconds on SSDs with
  power-loss protection to milliseconds elsewhere ([`../storage_engines/`](../storage_engines/)
  section 2) and costs throughput, since appends wait behind the flush.
- **Pick a log that fsyncs before acking.** Raft-based designs such as Redpanda fsync on a
  majority before acknowledging `acks=all` (relaxed "write caching" is opt-in); you pay the
  fsync on every write path instead of hoping the power domains are independent.

The worked trade-off for a queue you design yourself is in
[`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md#61-the-storage-path).

## 10. The idempotent producer: retries without duplicates

**The problem.** A produce request times out; the producer cannot know whether it was appended,
so it retries, and may duplicate. With several requests in flight, a retried request can land
after its successor: the partition is **reordered**.

**The mechanism.** The broker gives the producer a **producer id (PID)**; the producer numbers its
records per partition with a **sequence number**; the broker drops what it has already seen:

```cpp
// log_broker.hpp, PartitionLog::append
        if (pid >= 0) {
            const LastAppend last = producers.get(pid);
            if (seq <= last.seq) return seq == last.seq ? last.offset : -1;  // duplicate: already in the log
            if (seq != last.seq + 1)
                throw OutOfOrderSequence(f("pid {}: expected seq {}, got {}", pid, last.seq + 1, seq));
        }
```

A gap is rejected (`OUT_OF_ORDER_SEQUENCE_NUMBER`), so a retry can never be overtaken: the
successor is refused until the missing batch arrives. Kafka keeps metadata for the last 5 batches
per producer and partition, which is why idempotence requires
`max.in.flight.requests.per.connection <= 5`.

Measured by `simulate_retries` (300 records, 5 in flight, 5% of requests and 5% of responses lost):
without idempotence the log holds **321 records: 21 duplicates, and 22 places where a record is
directly followed by an earlier one** (the program calls them steps backwards); with it, exactly 300
in order. Over the check's 20 seeds: 215 duplicates and 288 steps backwards without, 20/20 exact
with.

**The limits.** The guarantee is per producer *session* and partition: a restarted producer gets
a new PID, so an application resend after a restart is a new record. That needs a
`transactional.id` (section 11) or a business id consumers dedupe on. **When not to use it:**
hardly ever; it is the default on modern clients.

## 11. Kafka transactions: exactly-once read-process-write

**The problem.** A processor consumes `orders`, writes `order-totals` and commits its input
offset. A crash after the write but before the commit reprocesses and writes again. The idempotent
producer cannot help: the resend is a new attempt by the application, not a network retry.

**The mechanism.** Make "write the outputs" and "commit the input offset" **one atomic write**. A
producer registers a `transactional.id` with a **transaction coordinator**, which maps it to a PID
and bumps an **epoch** each time a new instance initializes. The producer writes outputs, sends the
input offsets *into* the transaction, and commits; the coordinator writes a COMMIT marker into
every partition the transaction touched. Consumers with `isolation.level=read_committed` read up
to the **last stable offset (LSO)**, the start of the oldest open transaction, and skip aborted
records.

```cpp
// transactions.hpp, TxnCoordinator::init_producer
            if (st.ongoing) end(st, Control::Abort);  // roll back the predecessor's work
            ++st.epoch;                               // ... and fence it
```

```mermaid
sequenceDiagram
    participant A as App instance
    participant TC as Txn coordinator
    participant OUT as Output partition
    participant OFS as Offsets topic
    A->>TC: InitProducerId(tid) returns pid, epoch 3
    A->>OUT: records (pid, epoch 3), not yet visible
    A->>OFS: input offset 1200, pending
    A->>TC: EndTxn(commit)
    TC->>OUT: COMMIT marker
    TC->>OFS: COMMIT marker
    Note over OUT: read_committed consumers now see the records
```

**The numbers.** `run_pipeline` moves 300 messages in batches of 7 with a 5% crash chance after
every step (23 crashes). Without transactions the output has **387 records, 87 duplicates**. With
them, `read_committed` sees exactly the 300 transformed inputs, in order, while `read_uncommitted`
sees all 387: aborted attempts are physically in the log, markers hide them. Over the check's 10
seeds: 10/10 exact, 974 duplicates without.

**Zombie fencing.** Instance A starts a transaction and stalls (GC); its partitions go to B, which
processes the same batch; A wakes up and commits. Because B initialized the *same*
`transactional.id`, A's open transaction was aborted and its epoch is stale: `ProducerFenced`, and
the output is `['MSG-0', 'MSG-1', 'MSG-2']`. With an id per instance, A's commit succeeds and every
record appears twice. (KIP-447 lets the consumer-group generation do this fencing so one producer
can serve many partitions; the principle is the same.)

**Costs and limits.** Each transaction adds coordinator writes and a marker per partition, so
frameworks batch (Kafka Streams with `exactly_once_v2` commits every 100 ms by default). Output
becomes visible only at commit, adding latency, and **one hung transaction blocks the LSO** of its
partition until `transaction.timeout.ms` aborts it. And it covers effects **inside Kafka only**: an
email or card charge in the loop is still at-least-once.

**When not to use it:** when the sink is a database (store the offset with the effect, or use an
inbox, section 12), or when duplicates are harmless.

## 12. The dual-write problem, the transactional outbox and CDC

**The problem.** The order service must save the order **and** publish `OrderPlaced`: two systems,
no shared transaction. Save-then-publish loses the event on a crash in between (stock never
reserved); publish-then-save announces an order that does not exist. The disagreement is
permanent.

**The mechanism.** Write to *one* system atomically and derive the other from it:

1. **Transactional outbox:** insert an `outbox` row in the same database transaction as the order.
2. **A relay** publishes outbox rows: **polling** the table (`PollingRelay`: publish, then mark
   sent) or **CDC**, tailing the write-ahead log (`CdcRelay`, as Debezium does with the MySQL binlog
   or Postgres logical decoding). A crash between publishing and recording progress republishes:
   duplicates, never gaps.
3. **The consumer** dedupes with an **inbox**: the event id is inserted in the same transaction as
   the effect (`InboxConsumer`).

```mermaid
flowchart LR
    API["Order API"] -->|"one DB transaction"| DB[("orders + outbox<br/>tables")]
    DB -->|"WAL / binlog"| CDC["CDC relay<br/>(Debezium-like)"]
    DB -.->|"or poll unsent rows"| POLL["Polling relay"]
    CDC --> K["Broker topic<br/>order-events"]
    POLL --> K
    K --> C["Inventory consumer"]
    C -->|"one DB transaction:<br/>effect + inbox row"| CDB[("stock + inbox<br/>tables")]
```

**The numbers** (`./run messaging/outbox`, 200 orders, 10% crash probability per crash point):

| Mode | Orders saved | Events | Missing | Phantom | Duplicate events | Wrong effects |
|---|---|---|---|---|---|---|
| dual write (save, then publish) | 200 | 177 | **23** | 0 | 0 | 23 |
| dual write (publish, then save) | 177 | 200 | 0 | **23** | 0 | 23 |
| outbox + polling relay | 175 | 195 | 0 | 0 | 20 | **0** |
| ... consumer without inbox | 175 | 195 | 0 | 0 | 20 | 28 |
| outbox + CDC relay | 181 | 212 | 0 | 0 | 31 | **0** |

(Fewer orders are saved with the outbox: a crash *before* commit correctly fails the request.)

![Dual write vs outbox under crashes](images/outbox_consistency.svg)

**What to look at:** left, both dual writes disagree with the database for about 1 order in 10 at
a 10% crash rate (107 and 120 per 1,000), growing with the crash rate; both outbox variants stay
at exactly 0. Right, the price: 110 (polling) and 202 (CDC) duplicate events per 1,000 orders at
10%; our CDC relay saves its position only every few records, as connectors commit offsets
periodically, so it replays more. The inbox absorbs all of them.

| Option | Consistency | Latency | Cost | Use when |
|---|---|---|---|---|
| dual write | broken under crashes | lowest | trivial | never for anything that matters |
| 2PC / XA | atomic | high; blocks on coordinator failure | poor broker support | rarely |
| outbox + polling | at-least-once, outbox-id order | poll interval | relay, cleanup, DB load | modest volume |
| outbox + CDC | at-least-once, commit order | sub-second | connector cluster, WAL retention | high volume, CDC already run |
| event sourcing | the log is the truth | async reads | a new data model | event-centric domains (ledgers) |

**Practicalities.** Key events by aggregate id to keep per-order order; delete sent outbox rows
(with CDC you may delete in the same transaction: the WAL still carries the insert); Postgres needs
`wal_level=logical`, MySQL row-based binlogs; several polling relays need
`SELECT ... FOR UPDATE SKIP LOCKED` or a leader. Raw-table CDC without an outbox works but leaks
your schema to every consumer.

**When not to use it:** when the database is not the source of truth (use Kafka transactions), or
when the event can be derived later in batch.

## 13. Retries, poison messages, DLQs and parallelism on a log

**The problem.** A queue redelivers one failed message while others flow. A log cannot: the
committed offset is a single integer, so a consumer stuck retrying offset 1,000 blocks every later
record of that partition (head-of-line blocking), and skipping it loses it.

**The mechanism: retry topics.** On failure, publish the record to `orders.retry-1` (consumed
after a delay, say 1 minute), commit and move on; failures there go to `orders.retry-2` (10
minutes), then `orders.dlq`. The main partition never blocks (Uber's design, section 18). **The
cost:** retried records lose per-key order (version 2 can overtake a retried version 1), so make
consumers order-insensitive (versioned upserts) or park all later records of that key.

**Rules that keep DLQs useful:** alert on DLQ depth (an unwatched DLQ is data loss with extra
steps); keep error, attempt count and original offset in headers; build the redrive tool first;
send *permanent* errors (schema violations) straight to the DLQ, retry *transient* ones.

**Parallelism beyond partitions: the offset tracker.** A slow consumer (50 ms per record, a
database call) on a hot partition is capped at 20 records/s, and adding partitions remaps keys
(section 5). The alternative keeps one consumer per partition but hands records to a worker
pool, at most one in flight per key so per-key order survives. Records then *finish* out of
order, yet the partition still has a single commit point. Commit the highest finished offset and a
crash skips everything below it that was still running. `OffsetTracker` in `work_queue.hpp` keeps
the acked offsets *above* the commit point and commits the **lowest incomplete offset**:

```cpp
// work_queue.hpp, OffsetTracker::ack
        if (offset < committed) return committed;  // a replayed record finished again: nothing to do
        acked.insert(offset);
        while (acked.erase(committed)) ++committed;
        return committed;
```

`OffsetTracker(100)`: ack 102 -> 100, ack 101 -> 100, ack 100 -> 103. The check compares it with a
brute-force "smallest offset not yet acked" over 300 random ack orders (12,445 acks with duplicates
and stale acks): equal every time, and the acked set never holds an offset below the commit point.
`simulate_parallel_partition()` runs 400 records over 16 keys with a fetch window of 32 records past
the commit point: 8 workers finish in 60 time units instead of 379 (6.4x), but 16 workers only reach
6.6x. The window is the limit: a given key is missing from all 32 records with chance
$(15/16)^{32} \approx 0.13$, so the window holds about $16 \times 0.87 \approx 14$ different keys.
With one record in flight per key, at most about 14 workers can be busy, and fewer while a slow
record holds the commit point back. With a 2% crash after every record (20 runs, 225 crashes) it
loses nothing and keeps per-key order, at the price of 2,967 duplicates: a crash replays the
finished records above the commit point, at most the window (largest replay 30). The negative
control commits the highest acked offset instead and never processes 1,106 records. So the window is
the knob: parallelism grows with it, and so do memory and the worst-case replay, which the sink must
absorb idempotently (section 8). Kafka's share groups (KIP-932) move the same per-record
acknowledgement bookkeeping into the broker.

**Persisting the acked set: Confluent's parallel consumer.** `OffsetTracker` keeps `acked` in
memory only, which is why a crash replays every finished record above the commit point (the 2,967
duplicates). Confluent's parallel consumer commits the same lowest incomplete offset as the Kafka
offset, but also encodes *which offsets above it are already complete* into the commit's
**metadata** string (`OffsetAndMetadata.metadata()`, stored with the offset in
`__consumer_offsets`): it builds both a per-offset completion **bitmap** and a **run-length**
encoding of complete/incomplete runs relative to the committed offset, and keeps the smaller.
On restart or rebalance the new owner decodes the map and skips completed records,
so it re-runs only those that were really incomplete (plus any finished after the last commit,
since commits are periodic). The catch is the broker's `offset.metadata.max.bytes` limit (4,096
bytes by default): a wide window with scattered completions may not fit, in which case the map is
dropped from that commit (warning "Offset map data too large", replay falls back to the whole
window) and the consumer applies back-pressure, fetching less until enough records complete for
the map to shrink. Exercise 10 adds this to `OffsetTracker`.

## 14. Fan-out, fan-in and event schema evolution

**Fan-out.** A log fans out for free: each group reads the same partitions at its own offset
(read bandwidth, no extra writes). Queues fan out by copying (SNS to SQS, a fanout exchange). Fan-out *on write* vs *on
read* is the central trade-off of a feed ([`../interviews/05-news-feed.md`](../interviews/05-news-feed.md)).
**Fan-in** (many producers, one stream; or scatter-gather with a correlation id) needs a
deterministic key so related events meet in one partition.

**Event types.** *Event notification* ("order 17 changed"; consumers call back for details) is
small but couples consumers to the producer's API; *event-carried state transfer* (the event holds
the new state) lets consumers keep a copy and survive the producer's outage. Prefer the second
across teams.

**Schema evolution.** Events outlive their producers' deploys (compacted topics, forever), so
consumers must read old *and* new versions. Use Avro, Protobuf or JSON Schema with a **schema
registry** that rejects incompatible changes at produce time. Compatibility modes: **backward** (new readers can read old
data: the default in Confluent Schema Registry; upgrade consumers first), **forward** (old readers
can read new data; upgrade producers first), **full** (both). The safe moves: add optional fields
with defaults; never rename, re-type or reuse a field (in Protobuf never reuse a field number).
Breaking change? Publish a new topic (`orders.v2`) and dual-publish during the migration.

**Large payloads: the claim check.** Brokers are built for small messages: Kafka rejects records
over about 1 MB by default (`message.max.bytes`), SQS caps a message at 1 MiB (256 KiB before
August 2025), and a few large records inflate batches, replication and consumer memory for
everyone. Store the payload in object
storage ([`../blob_storage/`](../blob_storage/)) under a content hash and send only the pointer plus
the metadata consumers filter on. The object must be written *before* the event is published (or
consumers dereference a missing key), and its lifetime must exceed the topic's retention plus the
slowest consumer's lag. Shopify's CDC pipeline does exactly this for oversized rows (section 18).

## 15. Throughput and latency: batching, linger and the end-to-end path

**The problem.** Every request to a broker pays a fixed cost: a network round trip, request
parsing, a disk append, replication. Sending records one by one wastes almost all of it.

![Batching and linger](images/batching_linger.svg)

**What to look at:** left, the closed-form model `batching_throughput()`: one connection with one
request in flight, a fixed cost per request, a 100 MB/s link (100 million bytes per second). A
request takes its fixed cost plus the time of its bytes on the wire. For a 16 KB batch (16,384
bytes) at 1 ms per request that is 16,384 bytes / (1 ms + 0.164 ms) = 14.1 MB/s. A 1 KB batch moves
1.0 MB/s, 128 KB 56.7 and 1 MB 91.3 MB/s: a 90x lever. Middle and right, `simulate_linger()` (one
request in flight, 1 KB records): at low load `linger.ms` is pure added latency (mean 1.11 ms with
linger 0, 4.77 ms with 5, 13.07 ms with 20 at 200 records/s). Why 4.77: at 200 records/s, one more
record arrives during the 5 ms on average. The first record waits 5 ms, the second about half of
that, so the mean wait is (5 + 2.5) / 2 = 3.75 ms, plus 1.02 ms to send both. Under load, records
pile up while a request is in flight (**natural batching**): even linger 0 reaches 14.8 records per
request at 13,000 records/s, and all settings converge near 2.2 ms. Linger buys fewer, fuller
requests (less broker CPU, better compression) at moderate load. Kafka's default `batch.size` is 16
KB; `linger.ms` was 0 for most of Kafka's history and became 5 ms in Kafka 4.0 (KIP-1030).

**End-to-end latency** has more parts than the producer sees, and one of them surprises most
people: **consumers only read below the high watermark**, so a record reaches consumers after it
is replicated *regardless of the producer's acks setting*.

![Latency CDF and tail](images/latency_cdf.svg)

**What to look at:** a Monte Carlo of `e2e_latency_samples()` (linger up to 5 ms, ~0.25 ms network
hops, 2 followers fetching every ~2 ms, 1% of follower fetches stalled by up to 40 ms; a model, not
a Kafka benchmark). The producer's ack with acks=1 has p50 3.13 ms and p99 5.71 ms; with acks=all
p50 5.09 ms and p99 24.07 ms, because the slowest in-sync follower sets the tail: only 1% of the
fetches stall, but a record waits for two followers, so $1 - 0.99^2 \approx 0.02$ of the records
(2%) meet a stall, and the slowest 1% are all among them. The end-to-end curve (dashed) is the
*same* for both acks settings: p50 5.08 ms, p99 24.17 ms. Remove the follower stalls and the
end-to-end p99 drops to 7.98 ms. acks=1 only lets the *producer* stop waiting earlier, at the price
of section 9's losses; to fix an acks=all tail, fix the slowest replica (disk, GC, a noisy
neighbour).

## 16. Sizing a Kafka cluster

**Partitions.** One partition is written through one leader and read by one consumer per group. A
100 MB/s topic with 10 MB/s per partition on the producer side and 5 MB/s on the consumer side needs
100/10 = 10 partitions for its producers and 100/5 = 20 for its consumers, so 20. In general, with a
producer throughput of $p$ and a consumer throughput of $c$ per partition, a topic that must sustain
$T$ needs

```math
n_{\text{partitions}} \ge \max\left(\frac{T}{p}, \frac{T}{c}\right)
```

Consumers are usually the bound (a database write per record may manage 1 MB/s per partition:
100 partitions). Add growth headroom, since adding partitions later remaps keys (section 5), but
each partition costs files, memory, replication fetches and failover work.

**Brokers.** `size_cluster()` takes the maximum of three budgets, at least RF, plus one spare.
Worked example (100 MB/s peak, 30 MB/s average ingress, 7 days, RF 3, 3 consumer groups):

| Budget | Arithmetic | Brokers |
|---|---|---|
| storage | 30 MB/s × 604,800 s × 3 = **54.4 TB**; per broker 12 TB × 70% fill | 6.48 |
| network | in: 100 × 3 = 300 MB/s (producers + replication); out: 100 × 2 (replication) + 100 × 3 (groups) = 500 MB/s; per broker 10 Gb/s × 50% = 625 MB/s | 0.80 |
| disk writes | 100 × 3 = 300 MB/s; per broker 600 MB/s × 50% | 1.00 |
| **total** | max(6.48, 0.80, 1.00) rounded up, + 1 spare | **8** |

![Partitions and brokers needed](images/sizing.svg)

**What to look at:** left, partitions grow linearly with throughput and inversely with the slowest
side (1 MB/s consumers need 1,000 partitions for 1 GB/s). Right, with peak = 3x average, retention
dominates: at 100 MB/s average, 1 day of retention needs about 5 brokers, 7 days 23 and 30 days 94,
almost all for disk. That is why long retention moves to **tiered storage** (KIP-405: old segments
offloaded to object storage, see [`../blob_storage/`](../blob_storage/)). Cost at assumed list
prices: 54.4 TB on block storage at about \$0.08 per GB-month is about \$4,350/month; tiered to
object storage, only one copy of each closed segment is kept (the object store replicates
internally), about 18.1 TB at \$0.023 per GB-month, or roughly \$420/month. Broker count, not
bytes, then becomes the lever.

**Across regions.** A Kafka cluster lives in one region (stretching one cluster puts a cross-region
round trip in every acks=all write, [`../consensus/`](../consensus/) section 10). Multi-region means
*several clusters plus asynchronous replication* (MirrorMaker 2, Confluent Replicator or Cluster
Linking, Uber's uReplicator), with three consequences you must say out loud: (1) **offsets differ
between clusters**, so failing a consumer over needs an offset translation (MirrorMaker 2 emits
checkpoints mapping source to target offsets) or a replay from a timestamp, with duplicates either
way; (2) **async replication means RPO > 0**: records acknowledged in the lost region but not yet
mirrored are gone or late; (3) **topologies**: *active/passive* (consume in one region, fail over
with translated offsets) or *aggregate* clusters (every region's regional cluster is mirrored into
an aggregate cluster in each region, so consumers see all events; Uber's design, with an offset
sync service for active/passive consumers). Mirror loops in active/active setups are avoided by
prefixing topic names with the source cluster.

## 17. Choosing a broker

| System | Model | Ordering | Delivery | Retention / replay | Pick it when |
|---|---|---|---|---|---|
| **Amazon SQS** | managed queue (standard, FIFO) | best effort; FIFO per message group | at-least-once; FIFO dedupes sends within 5 min | up to 14 days, no replay after delete | AWS job queues with zero ops; per-message retry, delay, DLQ |
| **RabbitMQ** | AMQP broker: exchanges route to queues; quorum queues (Raft); streams | per queue | at-least-once with acks; publisher confirms | queues delete on ack; streams retain | rich routing (topic/headers exchanges), RPC-style work, moderate scale |
| **Apache Kafka** | partitioned replicated log; KRaft metadata | per partition | at-least-once; idempotent + transactional EOS | time/size retention, compaction, tiered storage | event streaming, CDC, stream processing, high throughput, replay |
| **Apache Pulsar** | stateless brokers + BookKeeper storage; exclusive, shared, failover, key_shared subscriptions | per partition (or per key with key_shared) | at-least-once; transactions | retention + tiered storage; geo-replication built in | multi-tenant platforms, both queue and stream semantics, many topics |
| **Amazon Kinesis Data Streams** | managed sharded log | per shard | at-least-once | 24 h default, up to 365 days | AWS streaming without running Kafka; each shard ingests 1 MB/s or 1,000 records/s |
| **NATS / JetStream** | core NATS: at-most-once pub/sub; JetStream: persisted streams, Raft-replicated | per stream | at-most-once (core), at-least-once (JetStream) | JetStream limits by age, size, count | lightweight, low-latency messaging, edge, request/reply |
| **Redis Streams** | in-memory log with consumer groups (`XADD`, `XREADGROUP`, `XACK`, pending entries list) | per stream | at-least-once (pending entries, `XAUTOCLAIM`) | bounded by memory (`MAXLEN`); durability as configured (AOF/RDB) | you already run Redis; small, fast streams; not a system of record |

**The question behind the choice** is rarely throughput; it is **replay and independent
readers** (log) vs **per-message retry, delay and priority** (queue), and who operates it at 3 a.m.
A managed service with fewer features usually beats a self-run cluster nobody understands.

## 18. Case studies

### LinkedIn: Kafka and "the log" as the unifying abstraction

- **Context:** LinkedIn moved high-volume activity data and metrics into both Hadoop and online
  systems.
- **Problem:** existing brokers were built around per-message state and delivery, not a firehose
  read by batch loaders and real-time services alike.
- **What they did:** a partitioned append-only log; consumers *pull* and own their offsets
  (sections 2 and 4); sequential I/O, batching, the page cache. Kreps' essay then made the log the
  integration backbone: every system connects to the log instead of to every other system. Ten
  systems need up to $10 \times 9 = 90$ direct pipes (this grows like $n^2$), but only 10 connections
  to one log.
- **Trade-off:** order only per partition; parallelism capped by partitions; replication and
  stronger guarantees came in later versions.
- **Lesson for your interviews:** "The log is the source of truth and each consumer owns its
  offset: replay and new consumers come for free."
- **Source:** Kreps, Narkhede, Rao, *Kafka: a Distributed Messaging System for Log Processing*,
  NetDB 2011; Jay Kreps, *The Log*, LinkedIn Engineering, 2013.

### Slack: the job queue that could not drain (outage, then redesign)

- **Context:** Slack runs work too slow for a web request (message fan-out, notifications,
  unfurls) through a Redis-based job queue.
- **Problem:** database contention slowed jobs, the queue filled Redis to its memory limit and
  enqueues failed. Dequeuing itself needed some free memory, so the queue stayed stuck after the
  database recovered and needed manual intervention: a backlog with a positive feedback loop.
- **What they did:** Kafka in front of Redis. A Go service (Kafkagate) writes each job durably to
  Kafka; a relay (JQRelay) feeds Redis at a rate-limited pace the workers can absorb. A backlog now
  lands on disk and recovery is a rate-limit change (section 7).
- **Trade-off:** one more hop and system to operate, some added latency.
- **Lesson for your interviews:** "A durable disk-backed buffer in front of anything memory-bound,
  with the drain rate as a knob: a backlog costs latency, not availability."
- **Source:** *Scaling Slack's Job Queue*, Slack Engineering, December 2017.

### Segment: exactly-once as dedupe on top of at-least-once

- **Context:** client libraries retry on flaky networks, so the same event arrives several times.
- **Problem:** destinations should see each event once.
- **What they did:** a client-generated message id; the input topic partitioned by that id so one
  worker owns each id (section 5); each worker checks an embedded RocksDB (with bloom filters) of
  recently seen ids and forwards only new messages: an inbox (section 8). The window is bounded by
  size, and the output topic is the source of truth for repairing the store after a crash.
- **Trade-off:** dedupe only within a window; per-worker state to snapshot and recover.
- **Lesson for your interviews:** "Exactly-once = at-least-once + a dedupe store keyed by a
  producer-generated id, partitioned so the lookup is local."
- **Source:** Amir Abu Shareb, *Delivering Billions of Messages Exactly Once*, Segment, 2017.

### Shopify: log-based CDC from a sharded monolith

- **Context:** Shopify's core MySQL is sharded; analytics and other systems need every change.
- **Problem:** query-based extraction missed deletes and intermediate states and loaded the
  production databases.
- **What they did:** Debezium on Kafka Connect, one connector per shard, reading the binlog
  (section 12's `CdcRelay`); a Kafka Streams job merges the per-shard streams into one topic per
  logical table, keyed by primary key. Records over Kafka's 1 MB default are compressed or, if still
  too big, stored in object storage with a pointer in Kafka (the claim check, section 14). The post
  reports p99 under 10 s from MySQL insert to Kafka, 400+ TB of CDC data, and about 65,000
  records/s on average over Black Friday 2020 (peaks near 100,000).
- **Trade-off:** a connector fleet and binlog retention to run; consumers coupled to table
  schemas unless an outbox or translation layer hides them.
- **Lesson for your interviews:** "CDC reads the commit log, so it sees every committed change in
  order without dual writes; I'd still publish a curated outbox event, not raw tables."
- **Source:** *Capturing Every Change From Shopify's Sharded Monolith*, Shopify Engineering, 2021;
  Gunnar Morling, *Reliable Microservices Data Exchange With the Outbox Pattern*, Debezium, 2019.

### Uber: retry topics and dead-letter queues on Kafka

- **Context:** event-driven services consume Kafka; some failures are transient, some permanent.
- **Problem:** retrying in place blocks the partition (section 13); dropping loses data.
- **What they did:** failures go to a chain of retry topics with their own consumers and delays,
  then to a DLQ topic, with tooling to inspect, purge and re-publish dead letters.
- **Trade-off:** no per-key order for retried messages; more topics and groups to run.
- **Lesson for your interviews:** "On a log I never retry in place: retry topics, then a DLQ, so
  the live partition never stops."
- **Source:** *Building Reliable Reprocessing and Dead Letter Queues with Apache Kafka*, Uber
  Engineering, 2018.

### Netflix Keystone: choosing durability per tier

- **Context:** the 2016 posts report on the order of 500 billion events and over a petabyte a day.
- **Problem:** the earlier batch pipeline to S3 had up to ~10 minutes of latency.
- **What they did:** "fronting" Kafka clusters ingest everything; a router forwards streams to S3,
  Elasticsearch and consumer-side Kafka clusters (fan-out by copying, section 14). The fronting
  tier deliberately ran replication factor 2, `acks=1` and unclean leader election *enabled*,
  accepting a measured daily loss rate under 0.01% because lossless delivery at that volume was
  judged cost-prohibitive. Instead of perfect replication they kept a cold-standby fronting
  cluster per cluster (replication factor 1, its own ZooKeeper) to fail producers over to.
- **Trade-off:** many clusters and a routing layer; a small, monitored data loss (section 9).
- **Lesson for your interviews:** "Choose durability per tier: telemetry may trade a measured loss
  rate for availability; payments may not."
- **Source:** *Evolution of the Netflix Data Pipeline* and *Kafka Inside Keystone Pipeline*,
  Netflix Technology Blog, 2016.

### AWS: avoiding insurmountable queue backlogs

- **Context:** AWS services use queues internally for asynchronous work.
- **Problem:** after an outage or surge, a FIFO backlog makes *every* message late, and with little
  spare capacity recovery is slow (section 7: 589 s to drain a 60 s outage at 10% headroom).
- **What they did:** the article's techniques: watch the age of the oldest message, prefer fresh
  work (LIFO-like or separate queues), shed stale work, isolate tenants into separate queues, cap
  retries with DLQs, keep spare capacity.
- **Trade-off:** fairness and strict order are given up for freshness during recovery.
- **Lesson for your interviews:** "Recovery time is backlog over spare capacity; I alert on
  oldest-message age and plan the drain rate."
- **Source:** David Yanacek, *Avoiding insurmountable queue backlogs*, Amazon Builders' Library.

## 19. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing a broker | "Use Kafka" | queue vs log by access pattern; picks managed vs self-run | asks who reads this in 2 years, replay needs, the ops team's skill, and the exit cost |
| Guarantees | "Kafka is exactly-once" | at-least-once + idempotent consumers; acks=all, min.insync=2 | names the failure each guarantee covers and the one it doesn't (disk loss, unclean election, external effects) |
| Keys and ordering | key by entity id | anticipates hot keys and repartitioning | puts invariants in transactions, not in message order; designs the key so ordering survives migrations |
| Operations | monitors consumer lag | alerts on lag in seconds per SLO; DLQ redrive tooling | capacity plan with N+1 consumers and drain math; game days for broker and AZ loss |
| Evolution | adds a field | schema registry with compatibility rules | treats events as public APIs with owners, versioning policy and deprecation windows |

- **The broker becomes the company's nervous system.** Once ten teams consume a topic, its
  schema is harder to change than any REST API. Govern topic ownership early.
- **Cost scales with fan-out and retention, not ingress.** Out-bandwidth is ingress × (RF − 1 +
  consumer groups); cross-AZ replication and consumption is often the largest line item in a cloud
  bill. Fetch-from-follower (rack-aware consumers, KIP-392) and tiered storage are the levers.
- **"Exactly-once" is a scope statement:** say what is inside the boundary (Kafka topics, one
  database) and what is outside (emails, payment APIs), which needs idempotency keys.
- **Partition count is a one-way door** for keyed topics: changing it reorders keys. Size for
  2–3 years of growth at day one, and keep the producer-side key stable across migrations.
- **Backlogs turn latency problems into availability problems.** Plan the drain: at 10% headroom
  a 1-minute outage costs 10 minutes of lateness, and a FIFO queue makes everyone late.
- **The question behind the question** in "design a notification system / chat / payment flow"
  is usually: where are the dual writes, what happens on redelivery, and how do you know a consumer
  is stuck? Answer those three before drawing more boxes.

## 20. Practical tips, debugging and common interview mistakes

- **Lag grows but consumers look healthy:** a poison message (one partition's offset stuck), a
  rebalance storm (consumers exceeding `max.poll.interval.ms`), or a hot key.
- **Duplicates after every deploy:** consumers are not committing on revocation; commit in
  `onPartitionsRevoked`, use cooperative rebalancing and static membership.
- **p99 produce latency doubled:** look at the slowest ISR follower (disk, GC, cross-AZ network)
  and at ISR shrink/expand churn; a flapping replica repeatedly stalls acks=all.
- **`NOT_ENOUGH_REPLICAS` errors:** the ISR is below `min.insync.replicas`; that is the system
  protecting you. Fix the replicas; do not lower the setting during an incident.
- **Offset out of range:** the consumer fell behind retention; size retention for the worst
  outage plus its drain time.
- **Interview mistakes:** claiming global ordering from Kafka; saying "exactly-once" without
  naming the boundary; forgetting the dual write between the database and the broker; using a log
  for jobs that need per-message delay or retry; more consumers than partitions; no DLQ; no word
  on schema evolution; picking a broker by brand instead of by access pattern.

## 21. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What do queues buy you over synchronous calls, and what do they cost?
   <details><summary>Answer</summary>

   Decoupling in time, load leveling, fan-out; five synchronous calls that are each up 99.9% of the time and fail independently leave you at 99.5% ($0.999^5 \approx 0.995$). Costs: eventual consistency, silent failure (lag, not errors), duplicates and ordering to handle, a broker to run.

   **Follow-up:** The broker itself is down for 10 minutes; what happens to checkout? — Without
   more design, checkout's write path is now only as available as the broker: the producer
   buffers in memory (Kafka's `buffer.memory`, 32 MB by default), which fills in seconds at high
   rates, then blocks or fails. A transactional outbox in the order database keeps checkout
   working and publishes when the broker returns.

   </details>

2. [Senior] Queue vs pub/sub vs log: when do you pick each?
   <details><summary>Answer</summary>

   Queue: competing consumers, per-message ack/retry/delay (jobs). Pub/sub: a copy per subscription (notify several systems). Log: retained, replayable, many readers at their own offsets (events, CDC, analytics). The difference is who owns the read position.

   **Follow-up:** A team needs per-message retry and also replay next year. Which shape? — Keep
   a log as the source of truth and build queue behaviour on top: retry topics and a DLQ
   (section 13), or fan out from the log into per-consumer queues. Some systems offer both
   natively (Pulsar's shared and key_shared subscriptions; Kafka's share groups, KIP-932, add
   queue-style consumption).

   </details>

3. [Senior] What is a visibility timeout and how do you choose it?
   <details><summary>Answer</summary>

   A receive hides the message until a deadline; undeleted, it reappears (at-least-once). Set it near the p99.9 processing time: too short and two workers run it concurrently (11 overlaps at 3 s vs 0 at 30 s for ~5 s jobs), too long and crash recovery waits. Extend leases with heartbeats for long jobs.

   **Follow-up:** Jobs take anywhere from 1 second to 2 hours. How do you set the timeout? — A
   modest timeout (minutes) plus a heartbeat that extends the visibility while the worker is
   alive, and a maximum runtime so a stuck worker eventually releases the message. SQS caps
   visibility at 12 hours; long jobs are better split into checkpointed steps.

   </details>

4. [Senior] What is a poison message and how do you contain it in a queue and in a log?
   <details><summary>Answer</summary>

   A message that always fails. Queue: redrive to a DLQ after `maxReceiveCount`. Log: you can't skip one offset, so publish it to a retry topic then a DLQ, commit and move on; otherwise it blocks its partition. Alert on DLQ depth.

   **Follow-up:** After a bad deploy the DLQ holds 50,000 messages. Now what? — Fix and deploy
   the bug first, then redrive in batches at a controlled rate (redriven messages compete with
   live traffic), with idempotent consumers because some attempts partially succeeded. Filter
   out messages that are permanently invalid instead of redriving everything.

   </details>

5. [Senior] How does Kafka guarantee ordering, and what breaks it?
   <details><summary>Answer</summary>

   Per partition only; keys hash to `murmur2(key) % n`. Broken by null keys, changing the partition count (12 -> 13 moves 92% of keys), non-idempotent retries with several requests in flight, retry topics, and multi-threaded processing of one partition without per-key sequencing.

   **Follow-up:** You must process one partition with 8 threads and still keep per-key order.
   How? — At most one record in flight per key (or hash keys onto 8 in-order worker queues), and
   commit only the lowest incomplete offset, keeping the acked offsets above it in memory
   (`OffsetTracker` in `work_queue.hpp`, section 13). Committing the highest finished offset
   instead lost 1,106 records in the check's 20 crash runs; the safe rule replays at most the
   fetch window, so the sink must be idempotent. Confluent's parallel consumer implements this
   and also encodes the completed offsets above the commit point in the commit metadata, so a
   restart skips them instead of replaying them.

   </details>

6. [Staff] How do you choose a partition key? What about hot keys?
   <details><summary>Answer</summary>

   The entity whose events must stay ordered (order id, user id), with enough cardinality to spread load. A hot key overloads one partition whatever the count: salt it and re-sequence downstream, give it its own topic, or pre-aggregate.

   **Follow-up:** One tenant is 30% of traffic and needs ordering; salting breaks it. Now what?
   — Ask what really must be ordered: usually per order or per account inside the tenant, so key
   by that and give the tenant its own topic or partitions. If whole-tenant order is truly
   required, its throughput is capped by one partition and you scale by making each message
   cheaper, not by adding partitions.

   </details>

7. [Senior] What happens during a consumer-group rebalance?
   <details><summary>Answer</summary>

   A join, leave or session timeout bumps the generation; the assignor redistributes partitions; owners resume from committed offsets, so uncommitted work is redone. Eager rebalancing pauses everything; cooperative (KIP-429) revokes only moved partitions; static membership avoids rebalances on restart; stale-generation commits are rejected.

   **Follow-up:** Rebalances happen every few minutes in steady state. Causes? — Consumers
   exceeding `max.poll.interval.ms` (slow processing between polls), GC pauses longer than the
   session timeout, rolling deploys without static membership, or autoscaling flapping. Reduce
   `max.poll.records` or move slow work off the poll loop, use cooperative rebalancing and
   `group.instance.id`.

   </details>

8. [Senior] Range vs round-robin vs sticky assignment?
   <details><summary>Answer</summary>

   Range keeps co-partitioned topics together but gives the first members every topic's extra partition ([4,2,2,2,2]). Round-robin balances but reshuffles (16 moves when a 5th member joins 24 partitions). Sticky is balanced with minimal movement (4, the brute-force minimum).

   **Follow-up:** Sticky assignment is balanced, yet one consumer is at 100% CPU. Why? — It
   balances partition counts, not traffic: hot partitions or topics with different rates make
   equal counts unequal load. Balancing by throughput needs a custom assignor using lag or rate
   metrics, or moving the hot keys.

   </details>

9. [Staff] 12 partitions at 1,000 msg/s each, consumers handle 2,500 msg/s. How many consumers?
   <details><summary>Answer</summary>

   Capacity says 12,000 / 2,500 = 4.8, so 5, but partitions are indivisible: with 5, two consumers own 3 partitions and fall 1,000 msg/s behind (60,100 lag after 60 s). 6 is stable; 8 survives one crash; more than 12 adds nothing.

   **Follow-up:** What is the minimum for N+1, and what about losing a whole zone? — Seven:
   after one crash six consumers own exactly two partitions each (2,000 msg/s, under 2,500). To
   survive losing one of three zones you need at least six survivors, so nine consumers, three
   per zone, and lag from the dead zone's partitions drains at the survivors' spare 500 msg/s
   each.

   </details>

10. [Staff] Derive the expected duplicates per consumer crash when committing every $k$ records.
    <details><summary>Answer</summary>

    The crash comes after 1, 2, ... or $k$ records since the last commit, each equally likely, so on average $(1 + \dots + k)/k = (k+1)/2$ are redelivered (measured 6.0 at $k=10$, 48.5 at $k=100$). With auto-commit every 5 s at 2,000 msg/s, about 5,000 per crash.

    **Follow-up:** The effect is a bank transfer and duplicates are unacceptable. What is the
    smallest change? — Store the consumed offset (or the message id) in the same database
    transaction as the effect, and on start seek to the stored offset; the consumer-group commit
    no longer matters. That turns any commit interval into exactly-once effects for that
    database.

    </details>

11. [Senior] Define at-most-once, at-least-once and exactly-once by commit order.
    <details><summary>Answer</summary>

    Commit then process: at-most-once. Process then commit: at-least-once. Exactly-once effects: make processing and commit atomic (transactions, or the offset stored with the effect) or dedupe by id. Delivery itself cannot be exactly-once over a lossy network.

    **Follow-up:** Can a consumer that writes to a database be exactly-once without Kafka
    transactions? — Yes: write the effect and the consumed offset (or an inbox row keyed by
    message id) in one database transaction and resume from the database's offset. Kafka
    transactions help only when the output is also Kafka.

    </details>

12. [Senior] What are the ISR and the high watermark? Why do consumers read only below the HW?
    <details><summary>Answer</summary>

    ISR: leader plus followers caught up within `replica.lag.time.max.ms`. HW: the minimum LEO over the ISR, so records below it are on every in-sync replica and survive any clean election. Reading only below it means a consumer never sees a record that later vanishes.

    **Follow-up:** A follower is still in the ISR but 25 s behind on a slow disk. What does that
    cost? — Until `replica.lag.time.max.ms` (30 s) evicts it, acks=all producers wait for it and
    the high watermark stalls, so producer and end-to-end latency both rise to its lag. A lower
    lag limit evicts sooner at the price of ISR churn; the fix is the slow disk.

    </details>

13. [Staff] Compare acks=0, 1 and all. When is an acks=all write still lost?
    <details><summary>Answer</summary>

    Simulated losses per 100,000 acked writes: 1,264 / 570 / 0. acks=all still loses with unclean leader election (767 and 231 per 100k) or when the ISR shrank to one replica (min.insync=1) whose disk then dies. Hence RF 3, min.insync 2, acks all, unclean off.

    **Follow-up:** All three replicas sit in one rack and the rack loses power. Did acks=all
    protect you? — No: acks=all means in every ISR member's page cache, and Kafka does not fsync
    by default, so a correlated power loss can lose acknowledged writes (section 9's fine
    print). Spread replicas with `broker.rack`, and use `flush.messages` or an fsyncing log for
    streams that must survive a whole-site power cut.

    </details>

14. [Staff] What does min.insync.replicas=2 cost?
    <details><summary>Answer</summary>

    Availability: with fewer than 2 in-sync replicas, acks=all writes fail with `NOT_ENOUGH_REPLICAS` (5.2% of attempts in the simulation vs 0.7% with 1). With RF 3 you keep writing through one broker loss and stop, rather than keep single-copy data, after two.

    **Follow-up:** Two of three brokers are down for an hour. What do producers see, and what do
    you tell the business? — acks=all writes fail with NOT_ENOUGH_REPLICAS for the hour;
    producers buffer, then error. That is correct for payments. For low-value topics you may
    temporarily lower `min.insync.replicas` and accept single-copy risk explicitly; never enable
    unclean election on critical topics. The decision is per topic, made before the incident.

    </details>

15. [Staff] Why did Kafka introduce leader epochs?
    <details><summary>Answer</summary>

    Truncating to a follower's own HW after restart was unsafe because the HW reaches followers lazily; some double failures lost committed records or diverged replicas. KIP-101 tags records with the leader epoch and truncates where the leader says the follower's last epoch ends (360/360 truncations match brute force in the check).

    **Follow-up:** With KRaft replacing ZooKeeper, does this truncation problem go away? — No:
    KRaft changes how the controller stores metadata and elects leaders, not how data replicas
    reconcile their logs. Followers still truncate by leader epoch (OffsetsForLeaderEpoch);
    KIP-101's mechanism is what makes that safe either way.

    </details>

16. [Senior] How does the idempotent producer work and what doesn't it cover?
    <details><summary>Answer</summary>

    PID + per-partition sequence numbers; the broker drops seen sequences and rejects gaps, so retries neither duplicate nor reorder (without it, 300 records gave 21 duplicates and 22 places where a record is followed by an earlier one; with it, none). A producer restart gets a new PID: application-level resends need a `transactional.id` or a business id.

    **Follow-up:** The producer application crashes and restarts mid-batch. What duplicates can
    appear, and how do you stop them? — The restarted producer gets a new PID, so anything it
    resends is a new record. A `transactional.id` fences the old instance and aborts its open
    transaction; otherwise give records a business id that consumers deduplicate on.

    </details>

17. [Staff] Walk through a Kafka read-process-write transaction.
    <details><summary>Answer</summary>

    Init (PID + epoch, aborting a predecessor's open transaction), begin, produce outputs, send the input offsets to the transaction, commit: COMMIT markers go to every touched partition. read_committed consumers stop at the LSO and skip aborted records: 300 exact outputs vs 387 with 87 duplicates without transactions.

    **Follow-up:** read_committed consumers stop making progress on one partition. Why? — An
    open transaction holds the last stable offset: a hung or very slow producer has not
    committed or aborted. Consumers wait until it ends or `transaction.timeout.ms` aborts it;
    find and abort it with the transaction tooling and alert on LSO lag.

    </details>

18. [Staff] What is a zombie and how is it fenced?
    <details><summary>Answer</summary>

    An instance that paused after its work was reassigned and then resumes writing. A new instance with the same `transactional.id` bumps the epoch and the old one gets `ProducerFenced`; consumer commits are fenced by group generation. Without fencing the zombie's commit duplicates output.

    **Follow-up:** The zombie also wrote to an external database. Does epoch fencing help? — No:
    the epoch fences only Kafka writes. Pass a fencing token (the producer epoch or group
    generation) to the database and reject writes with an older token, or make the write an
    idempotent upsert keyed by the input offset.

    </details>

19. [Senior] Explain the dual-write problem and the transactional outbox.
    <details><summary>Answer</summary>

    Writing the DB and the broker separately, a crash in between loses events or emits phantoms (23 of 200 orders at a 10% crash rate). The outbox row commits with the business row; a relay publishes it at-least-once; consumers dedupe with an inbox: 0 missing, 0 phantom, 0 wrong effects.

    **Follow-up:** The outbox table grows by 50 GB a day. What do you do? — Delete rows once
    published (with CDC you can delete in the same transaction, because the WAL already carries
    the insert), or partition the table by day and drop old partitions to avoid vacuum and index
    bloat in Postgres. Keep only as much as you need to re-publish recent events.

    </details>

20. [Staff] Polling relay or CDC for the outbox?
    <details><summary>Answer</summary>

    Polling: simple, latency = poll interval, load on the DB, needs cleanup and `SKIP LOCKED`. CDC (Debezium on binlog/WAL): sub-second and commit-ordered, but a connector fleet and WAL retention to run. CDC at volume or if you already run it.

    **Follow-up:** CDC lag jumps to 20 minutes during a bulk backfill of a source table. Why,
    and how do you protect it? — The connector reads the WAL in commit order, so outbox events
    queue behind millions of backfill changes, and WAL retention grows. Throttle the backfill or
    run it off-peak, exclude the table at the connector, and alert on replication slot lag.

    </details>

21. [Staff] Lag grows on one partition only. Debug it.
    <details><summary>Answer</summary>

    A key-level problem: a hot key, a poison message (committed offset stuck: inspect that record and the consumer errors), or a dependency only that key touches. Fix with retry topics/DLQ, salting or isolating the key. All partitions lagging points at capacity or a rebalance storm.

    **Follow-up:** The offending record parses fine and passes locally. Next step? — Reproduce
    with production conditions: fetch the record by offset and replay it in a staging consumer
    with production config, and look at what that key touches (a slow dependency, an oversized
    payload, a version conflict) in per-key traces. Meanwhile move it to the retry topic so the
    partition flows.

    </details>

22. [Staff] After switching to acks=all, producer p99 went from 6 ms to 24 ms. Why, and what do you do?
    <details><summary>Answer</summary>

    acks=all waits for the slowest in-sync follower: in the model 1% stalled fetches move p99 from 5.7 to 24 ms. Consumers already waited for replication (end-to-end latency is identical for both settings). Fix the slow replica (disk, GC, cross-AZ link, ISR churn); don't revert.

    **Follow-up:** The slow follower is in another AZ on purpose; you cannot just fix it.
    Options? — Accept the cross-AZ latency as the price of zone durability and reduce its
    variance (larger batches, tuned replica fetch settings, enough network headroom), or lower
    `replica.lag.time.max.ms` so a persistently slow follower leaves the ISR, accepting reduced
    redundancy while it is out. Do not silently drop to acks=1.

    </details>

23. [Staff] Size a cluster: 100 MB/s peak, 30 MB/s average, 7 days, RF 3, 3 consumer groups.
    <details><summary>Answer</summary>

    Storage: 30 MB/s × 604,800 s × 3 copies = 54.4 TB, at 12 TB × 70% = 8.4 TB per broker 6.5 brokers; network in 300, out 500 MB/s = 0.8 broker; disk 300 MB/s = 1 broker. Storage-bound: 7 + 1 spare = 8. Tiered storage would make it network-bound.

    **Follow-up:** Retention goes from 7 days to 90. What changes? — Local storage would be 30
    MB/s x 7,776,000 s x 3 ≈ 700 TB, about 83 brokers by disk alone. With tiered storage keep
    1-3 days locally and 90 days as one object-store copy, about 233 TB or roughly
    \$5.4k/month at \$0.023 per GB-month, and the broker count stays network-bound.

    </details>

24. [Principal] Design a notification pipeline that must not send duplicate pushes.
    <details><summary>Answer</summary>

    Outbox -> topic keyed by user id -> sender that records `notification_id` in a dedupe store and passes an idempotency key to the provider; retry topics then a DLQ. The provider call is outside any transaction, so shrink the window and dedupe on the device too. See [`../interviews/07-notification-system.md`](../interviews/07-notification-system.md).

    **Follow-up:** The push provider times out on 5% of requests and you cannot tell whether
    they were delivered. Now what? — Retrying risks duplicates, not retrying risks loss. Retry
    within a short window with a provider collapse key (APNs `apns-collapse-id`, FCM
    `collapse_key`) so duplicates collapse on the device, and dedupe by notification id in the
    app; for low-stakes notifications accept rare duplicates explicitly.

    </details>

25. [Principal] 40 teams share one Kafka cluster. What do you change over two years?
    <details><summary>Answer</summary>

    Ownership and contracts (topic owners, schema registry, versioned events); isolation (quotas, separate clusters or cells for critical paths); cost (tiered storage, fetch-from-follower, retention tiers); safe defaults (RF 3, min.insync 2, idempotence, DLQ tooling, lag SLOs in seconds); and routine topic migration via mirroring.

    **Follow-up:** Which changes would you refuse, even though teams ask for them? — A
    company-wide "exactly-once everywhere" mandate (latency and complexity where duplicates are
    harmless), one ever-larger shared cluster (maximal blast radius), and a home-grown broker.
    Spend the effort on contracts, tooling and isolation tiers instead.

    </details>

26. [Principal] Cross-AZ data transfer is the largest line of your Kafka bill. Where does it come from, and what do you do?
    <details><summary>Answer</summary>

    With replicas and clients spread over 3 AZs, each byte crosses AZs about 2/3 of the time on the way to the leader (the leader sits in one of three AZs at random, so two times out of three it is in another one), twice for replication (RF − 1), and 2/3 of the time per consumer group reading from a leader elsewhere. At 100 MB/s ingress, RF 3 and 3 groups: 67 + 200 + 200 ≈ 467 MB/s, about 1,210 TB a month, roughly \$24k/month at an assumed \$0.02 per GB crossing AZs. Levers: fetch-from-follower (KIP-392) removes most consumer crossings (≈ \$14k left), compression (zstd) shrinks every term, fewer groups re-reading the same data, and RF 2 or 1 only for re-creatable topics.

    **Follow-up:** Finance wants the bill cut in half without losing durability. In what order
    do you pull the levers? — Measure bytes per topic first: a few topics usually dominate. Then
    compression (no durability change, some CPU), fetch-from-follower for consumers,
    consolidating groups that re-read the same data, and tiered retention; reduce replication
    only for topics you can re-create.

    </details>

27. [Principal] A team proposes replacing Kafka with a Raft-based broker because "Kafka loses acknowledged writes on power loss". How do you evaluate it?
    <details><summary>Answer</summary>

    Quantify the risk first: an acknowledged write is lost only if every ISR member loses power before the OS flushes, which with `broker.rack` across 3 AZs takes a multi-zone power event. Compare that with the risks you already accept (unclean election settings, single-region clusters, producers without retries) and with the cost of the switch: client compatibility, operational skills, a mirrored migration of every topic, and fsync latency on every write. Usually the answer is per topic: `flush.messages` or a fsyncing log for the few irrecoverable streams, an outbox in the database as the source of truth so the log can be replayed, and no fleet-wide migration.

    **Follow-up:** They show a test where Kafka loses data under power cuts. Does that change
    your answer? — It confirms the mechanism, not the probability in your deployment: check
    whether the test put all replicas in one power domain and whether the affected topics carry
    irrecoverable data. Pay for fsync on those topics; rely on rack-aware placement for the
    rest.

    </details>

## 22. Exercises

1. **Break the high watermark.** In `ReplicatedPartition::advance_hw` (`log_broker.hpp`), use the
   *leader's* LEO (`l.log.log_end_offset()`) instead of `smallest_isr_leo()`. Predict which checks
   fail and why, then run `./run messaging/messaging_check`.

   <details><summary>Observed</summary>

   Three checks fail, all in section 4:
   - "acks=all, min.insync=2, clean election: no acknowledged write lost": a write is acked as
     soon as the leader has it, so a leader crash before any follower fetched it loses it.
   - "committed prefix (below HW) never changes": consumers read records only the leader holds,
     and a clean election to a follower makes them vanish.
   - "negative control: unclean leader election loses acked writes and un-commits": the control
     still loses writes (521), but its baseline ("clean elections never un-commit") no longer
     holds, so the comparison fails.

   </details>

2. **Break the idempotent producer.** In `PartitionLog::append`, accept any sequence above the last:
   delete the statement that throws `OutOfOrderSequence` on a gap. Predict what the check's section
   3 reports (hint: what happens to the retried record when it finally arrives?).

   <details><summary>Observed</summary>

   Exactly one check fails: "idempotent: log == sent sequence exactly (no dups, no reordering)",
   in 0/20 runs. A successor that overtook a lost batch is appended, so when the retry arrives its
   sequence number is below the last one and it is dropped as a duplicate. Records are lost and
   reordered, with no error anywhere.

   </details>

3. **Break the inbox.** In `InboxConsumer::run` (`outbox.hpp`), commit the effect and the inbox row
   in two *separate* transactions with a `maybe_crash(rng, p_crash)` between them. Which check
   fails, and why is the bug invisible without that crash point?

   <details><summary>Observed</summary>

   Only "inbox table => exactly-once effects" fails: a crash between the two commits applies the
   effect without recording the event id, so the redelivered event applies it again. Without the
   crash point the two commits always happen together and every test passes.

   </details>

4. **Static membership.** Add `group_instance_id` to `GroupCoordinator::join` so a member rejoining
   within the session timeout keeps its partitions. Success: rolling-restarting 6 consumers over
   24 partitions moves **0** partitions and triggers 0 rebalances. Reference today (sticky,
   leave then rejoin): 12 rebalances and **48** partition moves (4 out and 4 back per member).
5. **Cooperative rebalancing.** In `simulate_consumption`, count partition-rebalances of paused
   consumption under eager vs cooperative revocation; plot both against group size. Success,
   for the figure's scenario (24 partitions, group 1 -> 12 -> 1, 22 membership changes): eager
   pauses 24 partitions per change, **528** in total; cooperative sticky pauses only the moved
   ones, **98** (the figure's sticky total), a 5.4x reduction. Multiply by your pause per
   rebalance to get partition-seconds.
6. **Retry topics.** Add a poison-message rate to `simulate_consumption`: failures go to a delayed
   retry log, then a DLQ. Measure main-partition lag vs in-place retry, and the per-key order
   violations the retry path introduces. Success: (a) in-place retry with 1 + 10 + 60 s backoffs
   blocks its partition for 71 s per poison record, i.e. ~71,000 records of lag at 1,000 records/s,
   while retry topics keep main lag at ~0 (one processing time); (b) the share of retried records
   overtaken by a later record of the same key matches $1 - e^{-r d}$ within 5 percentage points
   (per-key rate $r$, retry delay $d$). Where the formula comes from: if later records of the key
   arrive at random at rate $r$ (a Poisson process), $e^{-r d}$ is the chance that none arrives in
   $d$ seconds. At $r = 0.01$/s and $d = 60$ s, $r d = 0.6$ and $1 - e^{-0.6} \approx 0.45$: about
   45%.
7. **Fetch from follower.** Add `fetch_from_replica()` that reads from a follower below *its* HW;
   measure how much staler follower reads are under `simulate_failures`. Reference: over 40 seeds
   with acks=all (seeds 0 to 39, the default options), an in-sync follower's HW trails the leader's
   by **0.57 records on average, median 0, p99 4** (1 record = 1 ms here). Success: your reads never
   return a record above the leader's HW (add that check), and your staleness matches these numbers.
8. **SQS FIFO.** Add message groups (one in-flight message per group) and a 5-minute dedup window
   to `WorkQueue`; check per-group order with 4 concurrent workers. Success: 0 per-group order
   violations over 10 seeds of `simulate_workers` with 15% crashes; a duplicate send within 300 s
   is dropped and one at 301 s is accepted; and the throughput ceiling shows up: 200 ~5 s jobs in
   **one** group take ~1,000 s however many workers you add, versus ~250 s with 4 workers and 20
   groups (no crashes).
9. **Ordered CDC.** Make `CdcRelay` publish to 4 partitions keyed by order id and show with a check
   that per-order event order equals commit order despite crashes. Success: over 10 seeds at the
   default 10% crash rate, 0 first deliveries out of order for their order id, and a negative
   control that picks a random partition per event shows some (> 0) on the same seeds.
10. **Persist the completion map.** Give `OffsetTracker` an `encode()` that turns `acked` into a
    commit-metadata string relative to `committed` (a bitmap and a run-length encoding of
    complete/incomplete runs; keep the shorter), and a `decode()` for the restarted consumer, as
    Confluent's parallel consumer does (section 13). In `simulate_parallel_partition`, commit the
    metadata with every offset commit and, on restart, rebuild the tracker from it and skip
    already-acked offsets. Add a `max_metadata_bytes` cap that drops the map when it does not fit.

    Success criteria:
    - Over the check's 20 crash runs (2% crashes, 8 workers, window 32): 0 records lost, per-key
      order intact, and **0** duplicates, down from 2,967 (every crash here happens after the
      commit, so nothing completed is ever re-run).
    - A brute-force check over 300 random ack orders: `decode(encode(t))` reproduces `committed`
      and `acked` exactly, and the encoding never exceeds the window in bits (4 bytes for a window
      of 32) plus a small header.
    - Negative control: with `max_metadata_bytes=0` the map is always dropped and the duplicates
      return to exactly 2,967, same seeds.
    - One sentence on why a periodic (not per-ack) commit brings back duplicates, bounded by the
      records acked since the last commit.
11. **Design:** a payments ledger that publishes `PaymentCaptured` exactly once to 5 teams,
    survives an AZ loss, and lets a new team backfill 90 days. Assume 500 captures/s on average
    (2,000/s peak) and 1 KB per event. One page with the
    [`../principal/`](../principal/) template: outbox or CDC, key, retention and tiering,
    acks/min.insync, consumer dedupe, schema policy, cost.

    Success criteria:
    - States the exactly-once boundary: where duplicates can still arise (relay, consumer
      restarts) and how each of the 5 consumers makes its effect idempotent.
    - Durability settings each tied to the failure they cover (RF 3 across AZs via
      `broker.rack`, min.insync 2, acks=all, unclean election off), plus the residual risk
      (correlated power loss before fsync) and whether you accept it.
    - 90-day retention sized and priced with section 16's prices, matching this reference within
      10%: 0.5 MB/s × 7,776,000 s = **3.89 TB** per copy; all local at RF 3 = 11.7 TB × \$0.08 per
      GB-month ≈ **\$930/month**; tiered (7 days local at RF 3 = 0.91 TB ≈ \$73, plus one
      object-store copy of 90 days, 3.89 TB × \$0.023 ≈ \$89) ≈ **\$160/month**.
    - A backfill plan with catch-up time and protection for the 5 live consumers: reading 3.89 TB
      at a 50 MB/s consumer quota takes about **21.6 hours** (3,888,000 MB / 50 MB/s); a
      separate consumer group, a quota, and reads served from tiered storage so the brokers' page
      cache keeps serving the live tail.
    - A schema policy (compatibility mode, owner, deprecation window) and a rollback plan for a
      bad producer deploy.
12. **Design:** a job system for 50 million thumbnails a day with priorities and a 5-minute SLA
    after a 30-minute outage. Queue or log? Compute the headroom you need with section 7.

    Success criteria:
    - Rates and backlog computed and within 2x: about 580 jobs/s on average (50M / 86,400), a
      stated peak factor, and about 1 million jobs queued by a 30-minute outage at the average.
    - Headroom derived from $T_{\text{drain}} = \text{backlog} / (\mu - \lambda)$: for example
      draining 1 million jobs in 10 minutes needs about 1,700 jobs/s of spare capacity, a total of
      about 2,300 jobs/s or roughly 4x the average, and the design says which jobs miss the SLA anyway (the backlog itself)
      and whether fresh work is served first.
    - Names the queue-vs-log trade-off (per-message retry, delay and priority vs replay), the
      priority mechanism and its starvation guard.
    - Visibility timeout and DLQ policy derived from the processing-time distribution.
    - Worker fleet cost in \$/month with arithmetic, and the blast radius of a poison image.

## 23. Resources

- Kreps, Narkhede, Rao, *Kafka: a Distributed Messaging System for Log Processing*, NetDB 2011.
- Jay Kreps, *The Log: What every software engineer should know about real-time data's unifying
  abstraction*, LinkedIn Engineering, 2013.
- Martin Kleppmann, *Designing Data-Intensive Applications*, O'Reilly 2017: chapter 11 (stream
  processing) and chapter 5 (replication).
- Apache Kafka documentation and KIPs: KIP-98 (exactly-once delivery and transactional
  messaging), KIP-101 (leader epochs), KIP-345 (static membership), KIP-405 (tiered storage),
  KIP-429 (incremental cooperative rebalancing), KIP-500 (KRaft), KIP-848 (next-generation
  consumer rebalance protocol), KIP-1030 (new producer defaults) at
  [cwiki.apache.org/confluence/display/KAFKA](https://cwiki.apache.org/confluence/display/KAFKA/Kafka+Improvement+Proposals).
- David Yanacek, *Avoiding insurmountable queue backlogs*, Amazon Builders' Library
  ([aws.amazon.com/builders-library](https://aws.amazon.com/builders-library/)).
- *Scaling Slack's Job Queue*, Slack Engineering, 2017.
- Amir Abu Shareb, *Delivering Billions of Messages Exactly Once*, Segment, 2017.
- *Building Reliable Reprocessing and Dead Letter Queues with Apache Kafka*, Uber Engineering, 2018;
  *Disaster Recovery for Multi-Region Kafka at Uber*, Uber Engineering, 2020.
- *Evolution of the Netflix Data Pipeline* and *Kafka Inside Keystone Pipeline*, Netflix
  Technology Blog, 2016.
- *Capturing Every Change From Shopify's Sharded Monolith*, Shopify Engineering, 2021.
- Gunnar Morling, *Reliable Microservices Data Exchange With the Outbox Pattern*, Debezium blog, 2019.
- Chris Richardson, *Microservices Patterns*, Manning 2018: transactional outbox, sagas.
