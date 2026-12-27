# Design a stock exchange (matching engine)

> **Asked at:** exchanges and trading firms (Nasdaq, NYSE/ICE, CME, Coinbase, Jane Street, Citadel, Hudson River Trading), crypto exchanges, fintechs, and big tech as a "hard mode" design · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`consensus`](../consensus/) (replicated log, leases, fencing), [`messaging`](../messaging/) (sequenced logs, idempotent sessions), [`architecture`](../architecture/) (event sourcing, snapshots), [`reliability`](../reliability/) (rate limits, kill switches, static stability), [`estimation`](../estimation/) (latency numbers, queueing), [`networking`](../networking/) (multicast vs unicast fan-out)
> **Prerequisite reading:** [`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp) (replay and snapshots), [`consensus/raft.hpp`](../consensus/raft.hpp) and [`consensus/quorum_latency.hpp`](../consensus/quorum_latency.hpp), [`consensus/lock.hpp`](../consensus/lock.hpp) (fencing tokens), [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A stock exchange inverts the usual interview: there is no database on the hot path, no
horizontal scaling of the core, and no eventual consistency. A **single thread** per order book,
fed by a **sequencer** that gives every message a sequence number, produces trades
**deterministically**; replication, recovery, audit and testing all become "replay the log". The
grading is on determinism, fairness, microsecond latency and what you do when something fails
(usually: halt rather than diverge).

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: asset class, order types, symbols, latency target, fairness rules | You know an exchange is a fairness machine |
| 5–10 | Estimates: messages/s peak vs average, per-symbol rate, journal size, book memory | Single thread is enough; the day fits in RAM and replays in minutes |
| 10–15 | APIs: FIX/binary order entry, execution reports, market data feed | Session sequence numbers, ClOrdID idempotency |
| 15–25 | High-level design: gateways → risk → sequencer → matching → publishers | The sequencer is the source of truth |
| 25–45 | Deep dives: order book and matching, sequencer and replay, LMAX-style latency, HA and failover, market data | Determinism, numbers, trade-offs |
| 45–60 | Failures (runaway algos, split brain), scaling, cost, evolution | Halts, kill switches, blast radius |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Equities, futures, crypto? Trading hours or 24/7? | 24/7 removes the nightly reset window for snapshots and upgrades |
| Order types: limit, market, IOC, FOK, stop, iceberg? | Each adds matching rules; stops need triggers on trade prices |
| Continuous matching only, or auctions (open/close)? | Auctions are a different algorithm (single clearing price) |
| How many symbols and messages per second? | Sets partitioning and the per-thread budget |
| Latency target? | Microseconds rule out disks, kernels and GC on the hot path |
| Who connects: member firms only? | Members connect via FIX/binary sessions from colocation; retail goes through brokers |
| Clearing and settlement in scope? | Usually no: we send trades to a clearing house |

**Functional:** accept new, cancel and cancel/replace orders; pre-trade risk checks; match by
**price-time priority** in a continuous limit order book; send execution reports to both sides;
publish a market data feed (every book change and trade) and a drop copy; trading halts (per symbol
and market-wide); deterministic replay for audit; send trades to clearing.

**Non-functional:**

| Property | Target |
|---|---|
| Latency (gateway in → ack/fill out) | p50 ~20 µs, p99 < 100 µs, p99.99 < 1 ms |
| Throughput | 1 M messages/s peak burst (≈ 47x average) |
| Fairness | Strict FIFO by arrival at the sequencer; equal access paths in colocation |
| Determinism | Same input sequence → bit-identical outputs |
| Durability | No acknowledged order or trade lost within the primary site; DR site may lag milliseconds |
| Availability | Trading hours 99.99%+; failover within seconds; **halt rather than diverge** |
| Auditability | Every input and output journaled with sequence numbers and timestamps |

**Reading the targets:** p99 < 100 µs means that 99 of every 100 messages take less than 100 µs, and
p99.99 < 1 ms that only 1 message in 10,000 takes longer than 1 ms. 99.99% of a 6.5-hour session
leaves 2.3 seconds a day for all failures together.

**Out of scope:** clearing and settlement, brokers' smart order routing, options pricing, the
regulatory reporting pipeline itself.

## 2. Back-of-the-envelope estimates

**Assumptions.** 8,000 symbols; 500 M order messages/day (new, cancel, replace) in a 6.5-hour
session; ~2% of messages trade; the busiest symbol takes up to 10% of messages in a burst; 500
member firms, 5,000 sessions; average resting depth 5,000 orders per symbol; 100 B per inbound
message, 40 B per market data message.

| Quantity | Computation | Result |
|---|---|---|
| Session length | 6.5 h x 3,600 s | 23,400 s |
| Average message rate | 500,000,000 / 23,400 s | **21,400 msg/s** |
| Peak burst (open, close, news) | design for | **1 M msg/s** (≈ 47x average) |
| Busiest book at peak | 10% x 1 M | **100k msg/s → 10 µs per message** |
| Trades/day | 2% x 500 M | **10 M trades**, 20 M execution reports |
| Input journal | 500 M x 100 B | **50 GB/day**; peak 100 MB/s |
| Output journal (acks, fills, book events) | ~2x input | ~100 GB/day |
| Resting orders | 8,000 x 5,000 = 40 M x 64 B | **2.6 GB** (+ ~0.6 GB order-id index) |
| Used-ClOrdID sets (sequenced dedupe, section 3) | up to 500 M x ~24 B | **~12 GB by the close**, in RAM; one hash probe (~100 ns cache miss) per order |
| One hot book | 50,000 orders x 64 B | **3.2 MB: fits in L3 cache** |
| Full-day replay | 500 M msgs / ~2–5 M msgs/s (no I/O, one thread) | **100–250 s** |
| Market data | ~1.5 events per message x 1 M x 40 B | **60 MB/s peak per feed** |
| Market data by unicast TCP | 60 MB/s x 2,000 subscribers | **120 GB/s**: impossible → multicast |

**So what.**
1. **One thread per book is enough.** The hottest book needs 10 µs per message; a simple matching
   step takes on the order of 100 ns–1 µs. LMAX publicly described its single-threaded business
   logic processing about 6 million orders per second. Concurrency inside a book would only add
   locks and nondeterminism.
2. **The whole day is 50 GB and replays in minutes.** Event sourcing (journal + snapshots) is the
   recovery, replication and audit mechanism. No database sits on the hot path.
3. **Books live in RAM and hot books in CPU cache**: choose cache-friendly arrays over pointer-heavy trees.
4. **Market data needs multicast**: unicast fan-out (120 GB/s) is about 10x what a 100 Gb/s NIC can send.
5. **A microsecond budget excludes an fsync per message** (tens of µs on fast NVMe, more on
   others): durability comes from synchronous replication to standby memory plus batched disk writes.

## 3. API design

**Order entry**: FIX for compatibility, a binary protocol (OUCH-like) for speed, over TCP sessions
from colocation. FIX tags used (standard FIX 4.x):

```text
NewOrderSingle (35=D): 11=ClOrdID 55=Symbol 54=Side(1 buy, 2 sell) 38=OrderQty
                       40=OrdType(1 market, 2 limit) 44=Price 59=TimeInForce(0 day, 3 IOC, 4 FOK)
OrderCancelRequest (35=F), OrderCancelReplaceRequest (35=G)
ExecutionReport (35=8): 37=OrderID 17=ExecID 150=ExecType 39=OrdStatus
                        32=LastQty 31=LastPx 151=LeavesQty 14=CumQty
```

The binary equivalent, fixed-size and little-endian, parsed without allocation:

```c
struct NewOrder {          /* 48 bytes on the wire                     */
  uint8_t  type;           /* 'O'                                       */
  uint8_t  side;           /* 'B' or 'S'                                */
  uint16_t flags;          /* time in force, post-only ...              */
  uint32_t symbol_id;      /* from the daily reference data             */
  uint64_t client_order_id;/* unique per session per day: idempotency   */
  int64_t  price_ticks;    /* integer ticks, never floating point       */
  uint32_t quantity;
  uint32_t session_id;
  uint64_t reserved[2];
};
```

- **Session layer:** every message carries a session sequence number (FIX `34=MsgSeqNum`); after a
  reconnect the client requests a resend from its last seen number, and duplicates are detected by
  sequence number. **ClOrdID** must be unique per session per day: a resubmitted order with a used
  ClOrdID is rejected, so a client unsure whether an order arrived can safely resend. That promise
  survives a gateway crash only if the set of used ClOrdIDs is **sequenced state**: the partition's
  engine checks `(session, ClOrdID)` against a per-day set that is built from the input journal,
  included in snapshots and therefore rebuilt identically by replay and on the standby (section 5).
  A resend of a lost order carries the same symbol, so it reaches the same partition and is caught
  (reusing a ClOrdID on another symbol is a client bug, not a duplicate execution).
- **Responses:** an ack (or reject with reason: risk limit, price collar, halted, unknown symbol),
  then fills as they happen.
- **Throttles:** per-session message rate limits (token bucket,
  [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)); excess is rejected, never
  queued (queueing adds latency to everyone).

**Market data** (ITCH-like, UDP multicast, binary): `AddOrder(seq, order_ref, side, qty, symbol, price)`,
`OrderExecuted(seq, order_ref, qty, match_id)`, `OrderCancel(seq, order_ref, qty)`,
`OrderDelete(seq, order_ref)`, `Trade`, `TradingStatus(symbol, halted)`. Every packet carries a
sequence number; gaps are filled from a retransmission service; late joiners start from a snapshot
channel. **Drop copy:** a read-only session that mirrors all of a member's executions to its risk
systems. **Admin** (halts, kill switches, reference data): authenticated with mTLS and two-person
approval, and every admin action enters the system **as a sequenced message**.

## 4. Data model and storage choice

**In memory (the matching engine):**

```text
Order      { order_id u64, symbol u32, side u8, price_ticks i64, orig_qty u32, leaves_qty u32,
             member u32, session u32, client_order_id u64, stp_key u32, seq u64, tif u8, prev*, next* }
PriceLevel { price_ticks i64, total_qty u64, count u32, head*, tail* }   // FIFO by seq
Book       { bids[]: PriceLevel by tick offset, asks[]: same,
             best_bid_idx, best_ask_idx, orders: hash map order_id -> Order*, status }
UsedIds    { per partition, per day: hash set of (session, client_order_id) }   // ClOrdID dedupe
```

`UsedIds` holds at most one entry per inbound message (FIX cancels and replaces carry their own
ClOrdID): 500 M x ~24 B ≈ 12 GB/day across all partitions, cleared at the start of each day.

**On disk and downstream:**

| Store | Contents | Key | Why |
|---|---|---|---|
| Input journal | Every sequenced inbound message | `(partition, seq)` | The source of truth; replay input |
| Output journal | Acks, fills, book events | `(partition, out_seq)` with `input_seq` | Audit; market data recovery |
| Snapshots | Serialized books + risk state + used ClOrdIDs + session state at `seq` | `(partition, seq)` | Bound replay time |
| Trades store (relational/columnar) | `trades(trade_id, symbol, price, qty, buy_order, sell_order, buy_member, sell_member, seq, ts)` | `trade_id`, index `(symbol, ts)` | Clearing, surveillance, reporting |
| Reference data | Symbols, tick sizes, lot sizes, price bands, member limits | `symbol_id`, `member_id` | Loaded before the open; changes intraday only as sequenced messages |

| Access pattern | Where | Latency need |
|---|---|---|
| Match an order | Engine memory | Sub-µs per step |
| Cancel by order id | Hash map → node → unlink | O(1), sub-µs |
| Best bid/offer | `best_*_idx` | O(1) |
| Recover a partition | Snapshot + input journal tail | Seconds |
| Trades for a member, a day | Trades store | Seconds (post-trade) |
| Audit: why did order X fill at Y? | Replay the journal up to X's sequence | Minutes |

Nothing on the left of this table touches a database. The trades store is fed asynchronously from
the output journal, like a projection in [`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp).

## 5. High-level design

```mermaid
flowchart LR
    M["Member firms<br/>colocated"] --> GW["Order gateways<br/>sessions, parse, throttle"]
    GW --> RISK["Stateless risk<br/>price collars, max qty"]
    RISK --> SEQ["Sequencer<br/>per-partition seq, timestamp"]
    SEQ --> JRN[("Input journal<br/>replicated")]
    SEQ --> ME1["Matching engine<br/>partition 1, one thread"]
    SEQ --> ME2["Matching engine<br/>partition N, one thread"]
    SEQ --> STBY["Hot standby engines<br/>same input, same output"]
    ME1 --> OUT["Output sequencer<br/>execution events"]
    ME2 --> OUT
    OUT --> GWR["Gateways<br/>acks, fills to members"]
    OUT --> MD["Market data publishers<br/>UDP multicast A and B"]
    OUT --> DROP["Drop copy"]
    OUT --> POST["Post-trade<br/>trades store, clearing"]
    MD --> SUBS["Subscribers"]
    MD --> RETX["Retransmit and<br/>snapshot servers"]
    CTRL["Control plane<br/>Raft: primary, epochs"] -.-> SEQ
    CTRL -.-> STBY
    JRN -->|"async"| DR["DR site<br/>journal replica"]
```

- **Gateways** terminate sessions, parse, check session sequence numbers, apply throttles, and
  normalize to the internal binary format. They keep no state the market depends on: ClOrdID
  uniqueness is enforced inside the partition's engine (section 3), so a backup gateway needs
  nothing from a dead one, and the session's sequence numbers and order statuses are rebuilt from
  the input and output journals before the session reopens. A gateway-only ClOrdID cache would forget on a
  crash, and a member's resend after failover would execute twice.
- **Pre-trade risk** is split by whether it has state. Stateless checks (price collars around a
  reference price, max quantity and notional per order) run before the sequencer, where they can be
  parallel and lose nothing on a crash. **Stateful** checks (a member's open exposure against its
  credit limit) must run **after** the sequencer, inside the partition's deterministic thread: that
  state decides whether an order trades, so it must be journaled, replicated to the standby and
  replayable like the book, or a failover would change outcomes. A member's exposure spans
  partitions, so each partition holds a pre-allocated slice of the member's limit (like a split rate
  limit), refilled by a central risk process through **sequenced** messages.
- **Sequencer**: assigns each message a partition-wide sequence number and timestamp, writes it to
  the replicated journal and hands it to the engine. **Arrival order at the sequencer is the
  market's definition of "first".**
- **Matching engine**: one thread per partition (a set of symbols), in-memory books, deterministic.
- **Hot standby** engines consume the same sequenced input and compute the same outputs, ready to
  take over.
- **Output sequencer and publishers**: fills and book events in sequence order to gateways, the
  multicast feed, drop copies and post-trade.
- **Control plane**: a small Raft group ([`consensus/raft.hpp`](../consensus/raft.hpp)) decides which
  sequencer/engine is primary and issues epochs; it is never on the per-order path.

**Critical path: a buy order that partially fills.**

```mermaid
sequenceDiagram
    participant C as Member
    participant G as Gateway
    participant R as Risk
    participant S as Sequencer
    participant B as Standby
    participant E as Matching engine
    participant P as Publishers
    C->>G: NewOrder buy 500 XYZ at 100.05, ClOrdID 7781
    G->>G: session seq ok, throttle ok
    G->>R: normalized order
    R->>R: collar ok, max quantity and notional ok
    R->>S: order
    S->>S: assign seq 88,412,907 and timestamp
    S->>B: replicate seq 88,412,907
    B-->>S: ack, in memory
    S->>E: seq 88,412,907
    E->>E: ClOrdID unused for session, credit slice ok, no self-match
    E->>E: best ask 100.04 has 300, fill 300, rest 200 at 100.05
    E->>P: Executed 300 at 100.04, AddOrder 200 at 100.05
    P->>G: ack and fill reports for both sides
    P->>P: multicast book events after replication confirmed
    G-->>C: ExecutionReport partial fill 300 at 100.04, leaves 200
```

The order is matched only after its sequence number is replicated, so a failover can never forget a
trade that someone was told about.

## 6. Deep dives

### 6.1 The order book and the matching algorithm

**Price-time priority:** a buy matches the lowest asks first; at one price, the earliest resting
order (lowest sequence number) first. The core loop, with the structures of section 4 (it allocates
no memory):

```cpp
void match_buy(Book& book, Order& order) {
    while (order.leaves_qty > 0) {
        PriceLevel* level = book.best_ask();  // nullptr when no sell order is left
        if (!level || level->price_ticks > order.price_ticks) break;
        while (order.leaves_qty > 0 && level->head) {
            Order& resting = *level->head;  // the oldest order at this price
            if (order.stp_key && resting.stp_key == order.stp_key) {  // self-trade prevention
                apply_stp(book, order, resting);  // cancels or reduces one of them, or both
                continue;                         // a canceled order has leaves_qty = 0
            }
            const uint32_t qty = std::min(order.leaves_qty, resting.leaves_qty);
            emit_trade(level->price_ticks, qty, order, resting);  // at the resting price
            order.leaves_qty -= qty;
            resting.leaves_qty -= qty;
            level->total_qty -= qty;
            if (resting.leaves_qty == 0) book.pop_head(*level);  // O(1) unlink, out of the id map
        }
        if (!level->head) book.remove_level(*level);  // best_ask() moves to the next price
    }
    if (order.leaves_qty == 0) return;
    if (order.tif == Tif::Day) book.add(order);  // rests at its price, last in the FIFO queue
    else emit_cancel(order, "IOC remainder");
}
```

The invariant after every message in continuous trading: **the book is not crossed** (best bid <
best ask). It is a perfect property-test oracle against a brute-force matcher that sorts all
resting orders.

| Option for price levels | Add | Cancel | Best price | Cache behaviour | When |
|---|---|---|---|---|---|
| Balanced tree (red-black) of levels | O(log P) | O(1) with id map | O(1) with cached min/max | Pointer chasing | General purpose, wide price ranges |
| Binary heap of orders | O(log n) | **O(n)** to find | O(1) | Good | Never: cancels dominate |
| **Array indexed by price tick** around the reference price | O(1) | O(1) with id map | O(1) amortized scan to next non-empty (a long scan is rare: spread over all messages it costs a constant) | Contiguous, prefetch-friendly | **Liquid symbols within price bands** |
| Array + tree for far-away prices | O(1) near, O(log P) far | O(1) | O(1) | Good | **Default** |

**Choice:** a tick-indexed array covering the price band (collars make far-away prices rare), a tree
for outliers, intrusive doubly-linked FIFOs per level, and a hash map from order id to node. Cancels
must be O(1): in markets with heavy automated trading, the large majority of orders are canceled
rather than executed. Integers in ticks everywhere: floating-point results depend on the order of
the additions ((0.1 + 0.2) + 0.3 and 0.1 + (0.2 + 0.3) differ in the last digit), so a
floating-point price can differ in the last bit between two machines and break determinism.

**Cancel/replace priority rule:** reducing quantity keeps time priority; increasing quantity or
changing price loses it (cancel + new order at the tail). It must be in the spec because members'
strategies depend on it.

**Self-trade prevention (STP).** A firm running several strategies can send a buy that would match
its own resting sell. That trade changes no beneficial ownership, prints volume that never happened
and can look like a wash trade to surveillance (section 9), so venues let members tag orders with an
STP key (member, account or a member-chosen group) and pick what happens when the incoming order
would match a resting order with the same key: **cancel newest** (cancel the incoming remainder),
**cancel oldest** (cancel the resting order and keep matching), **cancel both**, or **decrement**
(reduce both by the smaller quantity, no trade printed). CME Globex's self-match prevention, for
example, cancels the resting or the aggressing order per the order's instruction (resting by
default); other venues also offer cancel-both or decrement. Two design consequences: the check runs **inside** the
deterministic engine at the moment of the match (`apply_stp` above), because only there is the
resting order known, and the STP key and mode travel in the sequenced order, so replay and the
standby make the same decision. Cost: one integer comparison per match step.

### 6.2 The sequencer and deterministic replay

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Database transaction per order | Book rows in a DB, row locks | Familiar, durable | Milliseconds per order; lock contention on hot books; nondeterministic interleaving | Low-volume venues |
| Multi-threaded engine with locks | Threads share books | Uses cores | Lock contention, nondeterminism, impossible audits | Never for a book |
| **Sequenced log + single-threaded deterministic engine** (state machine replication) | Sequencer orders all input; engines are pure functions of the log | Replicas by replay; recovery = snapshot + replay; audit = replay | The sequencer is critical; per-partition throughput bounded by one core | **Default** |
| Redundant active engines + output comparison | Two engines, compare outputs, vote | Detects nondeterminism and hardware faults | 2x cost; comparison latency | Extra assurance |

**What determinism requires** (each item is a real bug class):
- No wall-clock reads in the engine: time comes from the sequencer's stamp in the message.
- No randomness, no iteration over hash maps whose order depends on memory addresses.
- Integer arithmetic only; identical binaries and configuration on all replicas.
- Every external input, including admin actions (halts, limit changes, new symbols), arrives as a
  sequenced message. A halt typed into one engine's console would fork the replicas.

**Event sourcing** ([`architecture/event_sourcing.hpp`](../architecture/event_sourcing.hpp)): the input
journal is the event store, books are a fold over it. Snapshots bound recovery: with snapshots every
5 minutes and an average of 21,400 msg/s, replay after a crash is 21,400 x 300 = 6.4 M messages, about
**1–3 s** at 2–5 M msg/s. Even a full-day replay (500 M) is a few minutes. Snapshot without stopping
the engine by taking it on a standby replica at a known sequence number.

**Testing falls out of determinism:** replay yesterday's production journal against today's build in
a test environment and diff the outputs byte for byte. Any difference is either an intended rule
change or a bug.

### 6.3 Low latency, LMAX-style

| Option | How it works | Latency | Cost | When |
|---|---|---|---|---|
| Thread-per-request, locks, queues | Conventional server | 100s of µs to ms, jittery | Easy | Non-latency-critical venues |
| **Single-writer pipeline with ring buffers** (LMAX Disruptor) | Pre-allocated ring buffers between stages; one thread owns each piece of state; busy-spin consumers | **µs**, low jitter | Specialized engineering | **Default for the core** |
| FPGA/hardware for gateways and feed handlers | Parsing and risk checks in hardware | Sub-µs per stage | Expensive, slow to change | Hottest parsing paths only |

**The LMAX pattern:** an input ring buffer is filled by the network receiver; the journaller, the
replicator and the unmarshaller read it in parallel; the business-logic thread (matching) reads an
entry only after journal and replication have passed it; results go to an output ring buffer read
by publishers. Each ring slot is pre-allocated (no garbage collection), each sequence counter has a
single writer (no locks, no CAS contention), and consumers batch: when a stage falls behind, it
processes everything available at once, so throughput rises exactly when load does.

**Mechanical sympathy checklist:** pin threads to isolated cores and busy-spin (a context switch or
wake-up costs microseconds); keep books in contiguous arrays (a cache miss is ~100 ns, the entire
budget of a matching step); kernel-bypass networking (user-space NIC access) to avoid syscalls;
fixed-size binary messages; no allocation and no logging on the hot path (log by journaling the
input, which you do anyway); disable CPU frequency scaling; measure with hardware timestamps on the
NIC.

**Latency budget** (illustrative targets, not measurements):

| Stage | Budget |
|---|---|
| Gateway receive, parse, session checks | 2–5 µs |
| Pre-trade risk | 1–2 µs |
| Sequencer stamp + replicate to standby (one in-rack round trip, kernel bypass) | 5–15 µs |
| Matching | < 1 µs |
| Output, gateway encode and send | 2–5 µs |
| **Total, gateway to gateway** | **~10–30 µs** |

The queueing lesson from [`estimation`](../estimation/) applies: at 1 M msg/s and a 1 µs service
time a matching thread is at 100% utilization and waits explode. With random arrivals the time in
the system is the service time divided by $1 - \rho$, where $\rho$ is the utilization: 2x at 50%,
3.3x at 70%, 10x at 90%. Keep each engine's peak utilization under ~50–70% by partitioning hot
symbols onto their own threads.

### 6.4 Replication and failover without losing determinism

| Option | How it works | Commit latency | Loses on failover | When |
|---|---|---|---|---|
| Async journal to disk only | Engine runs ahead of disk | ~0 | Everything since the last flush | Never for a primary site |
| fsync per message | Durable before match | Tens of µs and more per message (batching helps) | Nothing | Lower-volume venues |
| **Synchronous replication of sequenced input to a hot standby in memory** (+ batched disk) | Sequencer waits for the standby's ack before releasing to matching | One in-DC round trip, ~5–15 µs with kernel bypass | Nothing unless both machines fail together | **Default within the primary site** |
| Raft-replicated sequencer, 3 nodes in-DC (e.g. Aeron Cluster style) | Majority ack per batch | RTT to majority + persistence; µs-scale in one DC | Nothing with a majority alive | When automatic leader election must be built in |
| Cross-region synchronous | Quorum spans regions | Tens of ms (the [`consensus`](../consensus/) table: US east to Europe ~80 ms RTT) | Nothing | **Never on the trading path** |
| Async replication to a DR site | Journal shipped continuously | 0 on the path | The last milliseconds | **DR** |

The commit-latency formula from [`consensus/quorum_latency.hpp`](../consensus/quorum_latency.hpp) (RTT
to the majority-th closest replica, counting the leader itself as the closest, plus persistence) is
why the quorum must be in one building: 1.5 ms across three zones is already 50 to 150 times the
whole 10–30 µs budget.

**Split brain is the real danger.** Two primaries assigning different orders to sequence 88,412,908
would create two markets. The control plane (a Raft group) grants a primary **epoch**; every
sequenced message carries it; standbys, gateways and publishers reject messages from an older epoch:
the fencing token of [`consensus/lock.hpp`](../consensus/lock.hpp) applied to a stream. The failover:
detect the primary's death (missed heartbeats, ~100s of ms), the control plane bumps the epoch, the
standby (already at the same sequence) becomes primary, gateways reconnect or are redirected, and
clients reconcile via session sequence numbers and resend requests.

**DR site failover is a business decision.** Async replication means the DR site may lack the last
milliseconds of trades. The safe procedure is to **halt**, reconcile the last sequence numbers with
member firms and the clearing house, then reopen. Exchanges choose consistency over availability
here because a trade that "un-happens" is worse than an hour without trading.

### 6.5 Market data distribution and fairness

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Unicast TCP per subscriber | Send each subscriber its copy | Reliable, simple | 120 GB/s at 2,000 subscribers; slow consumers back up | Retail and cloud distribution via vendors |
| **UDP multicast, sequenced, A and B feeds** | The switch replicates; two identical feeds on separate paths; receivers take the first copy of each sequence number | One stream regardless of subscribers; loss on one path covered by the other | Gaps need recovery; multicast only inside managed networks | **Colocation and direct feeds** |
| Conflated feed | Send only the latest state every N ms | Slow consumers keep up | Loses individual events | Displays, retail |

**Gap recovery:** a receiver that sees sequence 1,005 after 1,003 requests 1,004 from a
retransmission server (TCP), or, if far behind, loads the snapshot channel at sequence $s$ and
applies the live feed from $s+1$. **Publish only what is durable:** book events go out after the
input is replicated, so a failover never retracts a trade the market already saw.

**Fairness** is engineered: equal-length cables from every colocated cabinet; one sequencer per
partition, so FIFO is defined at one point; the same feed to everyone at the same moment.
Alternative market designs exist precisely because speed races are costly: IEX's 350-microsecond
"speed bump" and the frequent batch auctions proposed by Budish, Cramton and Shim.

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| **10x messages** (10 M msg/s peak) | Busiest partitions exceed one core | Finer partitions: hot symbols get dedicated threads and machines; the busiest single book (1 M msg/s, 1 µs each) would keep one thread 100% busy, and the 60% rule of section 10 allows only ~0.6 M msg/s: cut the matching step below 0.6 µs, throttle per session and price more aggressively for message-heavy members |
| More symbols | Partition count, reference data | Partition by symbol range; rebalancing only between sessions (overnight), never intraday |
| Market data volume | Feed bandwidth | Split feeds by symbol range on separate multicast groups |
| New asset classes, 24/7 | No nightly window | Rolling upgrades with standby promotion; snapshots on standbys; per-partition maintenance halts |
| Multi-region | Fairness and latency | **One matching location per market**; other regions get gateways that forward (with the extra RTT, which is why firms colocate) and market data replicas |

There is no "add another region for active-active matching": two matching locations for one book
mean two orders of arrival, which is two markets.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | Market impact |
|---|---|---|---|
| Matching engine crash | Heartbeats, sequence stalls | Standby at the same sequence takes over with a new epoch | Sub-second to seconds pause |
| Sequencer crash | Control-plane heartbeats | Standby sequencer promoted; epoch fencing | Seconds; sessions resend |
| Network partition between primary and standby | Replication acks stop | Primary halts accepting rather than run un-replicated; control plane decides | Brief halt, no divergence |
| Gateway crash | Session drop | Members reconnect to a backup gateway; it rebuilds session state from the journals, and the engine's sequenced ClOrdID set rejects duplicate resends | Seconds for those members |
| Market data packet loss | Sequence gaps | A/B arbitration; retransmission; snapshot channel | None or brief for one subscriber |
| Runaway algorithm at a member | Message rates, position growth | Per-session throttles, credit limits, **member kill switch** (cancel all, block new) | Contained to that member |
| Erroneous price (fat finger) | Price collars | Reject outside the band; LULD-style pauses; erroneous-trade rules | Order rejected |
| Bad release | Determinism diff in pre-production replay; canary partition | Replay yesterday's journal before deploy; roll back by redeploying the old binary and replaying | Avoided |
| Primary site loss | Site monitoring | Halt, reconcile, reopen at DR | Minutes to hours of no trading |

**Two real lessons.** Knight Capital (August 1, 2012): a deployment left old code active on one
of eight servers, and a repurposed flag triggered it; the firm sent millions of unintended orders
and lost roughly \$440–460 million in about 45 minutes (SEC order, 2013). Per-member kill switches
and credit limits at the venue bound that blast radius. NYSE (July 8, 2015) halted trading for
several hours after a software rollout created a configuration incompatibility: deployment
safety and replay-based release testing apply to exchanges as much as anywhere
([`reliability`](../reliability/)).

## 9. Security, privacy and abuse

- **Access:** only member firms over private connections in colocation or leased lines; sessions
  authenticated per member; admin actions with mTLS, two-person approval and journaling.
- **Fairness as security:** no privileged paths, identical cable lengths, feed published to all
  simultaneously; any member-specific latency advantage is a regulatory problem.
- **Market abuse surveillance** (spoofing, layering, wash trades) runs on the output journal
  asynchronously; replay makes investigations exact. Self-trade prevention (section 6.1) stops
  accidental self-matches at the source, so surveillance sees mostly intentional patterns.
- **Confidentiality:** order identities are not in the public feed (only anonymous order
  references); drop copies are per member.
- **Regulatory controls:** in the US, broker-dealers with market access must have pre-trade risk
  controls (SEC Rule 15c3-5); venues add price bands and trading pauses (Limit Up-Limit Down).
- **DoS:** throttles per session and per member at the gateway; malformed messages disconnect the
  session.

## 10. Observability and SLOs

| SLI | SLO | Alert |
|---|---|---|
| Gateway-to-gateway latency (NIC hardware timestamps) | p99 < 100 µs, p99.99 < 1 ms | Any 1-second window above |
| Standby sequence lag | 0 at steady state | > 0 for 100 ms |
| Determinism: primary vs standby output hash per 10k messages | Equal | Any mismatch: page, prepare to halt |
| Market data gaps per subscriber-hour | ~0 | Retransmission request spikes |
| Engine utilization at peak | < 60% | Above: repartition hot symbols |
| Book invariants (not crossed, level totals = sum of orders) | Always | Any violation halts the symbol |
| Kill-switch and throttle activations | Rare | Every activation is reviewed |

Latency is measured as a full distribution per second: averages hide the microbursts that members
care about ([`observability`](../observability/) explains why averaged percentiles are wrong).

## 11. Cost

Approximate hardware and colocation prices; use for ratios.

| Item | Arithmetic | Monthly |
|---|---|---|
| Matching, sequencer, standby, DR servers | 8 partitions x 3 copies = 24 servers | |
| Gateways (2 sites) | 12 x 2 = 24 servers | |
| Market data, retransmission, journal, post-trade | ~12 servers | |
| Servers total | 60 x ~\$25k (high-clock CPUs, kernel-bypass NICs) = \$1.5 M, over 36 months | ~\$42k |
| Low-latency switches | 10 x ~\$30k = \$300k, over 36 months | ~\$8k |
| Colocation space and power | 10 racks x ~\$3k | ~\$30k |
| Inter-site lines, market data distribution | flat estimate | ~\$20k |
| **Total infrastructure** | | **~\$100k/month** |

Infrastructure is small; people, certification, regulation and the cost of an outage dominate. A
halted market stops every member's business, and an error in a fill is a regulatory event. **The
lever is not cheaper hardware but fewer, better-understood components**: a deterministic core
that can be replay-tested before every release is cheaper than any amount of operational heroics.
Running on generic cloud instances would save little money and lose the latency and fairness
guarantees (shared hosts, variable network paths).

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Order API, a matching service, a DB | Price-time priority, order types, market data, risk checks, latency targets | Frames the exchange as a fairness and determinism machine; halts and DR as product decisions |
| Data & storage | Orders table, trades table | In-memory book with O(1) cancels; journal + snapshots | Event-sourced core; every input (admin too) sequenced; replay as audit, recovery and test |
| Scaling | Horizontal service replicas | Partition by symbol, one thread per partition | Utilization targets from queueing math; hot-symbol isolation; why there is no active-active matching |
| Failure handling | Retries, DB failover | Hot standby, session resend, kill switches | Epoch fencing on the sequenced stream; publish-after-replicate; halt rather than diverge |
| Cost / operability | Server count | Colocation and hardware bill | Cost of an outage and of nondeterminism dominate; replay-based release gating |
| Evolution | Add order types | Add symbols and partitions | 24/7 trading without maintenance windows; market-structure changes (auctions, speed bumps) as configurable rules |

**Principal-only insights.**
1. **Determinism is the architecture.** One sequence, one result: replication, recovery, audits,
   testing and incident investigations all reduce to replaying the log.
2. **The sequencer defines fairness.** "First" means first at one point; the engineering (cable
   lengths, single sequencer per partition) exists to make that point equally far from everyone.
3. **Publish only what is durable.** Market data or fills sent before replication can disclose
   trades that a failover forgets; the order of operations is a correctness rule, not an optimization.
4. **Consistency over availability, explicitly.** An exchange halts rather than run two diverging
   books; DR failover includes a reconciliation step with members because async replication has RPO > 0.
5. **Risk controls are the blast-radius tool.** Per-member kill switches, credit slices and price
   collars contain a runaway client the way cells contain a bad deploy.
6. **Draw the line at state, not at component.** Anything whose state can change whether an order
   trades (credit used, halts, reference data, kill switches, used ClOrdIDs, self-trade keys) belongs on the sequenced,
   deterministic side of the line; stateless validation can sit in front, in parallel. Otherwise a
   failover replays the book but not the state that admitted the orders, and outcomes change.
7. **Capacity is bought for messages that never trade.** With ~2% of messages trading, 98% of the
   hot path, journal and market-data bandwidth serves orders that are canceled or rest; fee schedules
   and message-to-trade ratio limits are capacity controls as much as business policy, and the
   principal puts them in the design next to the hardware.

## 13. Common mistakes and red flags

- A database transaction per order, or locks around a shared book.
- Multi-threaded matching on one book "for throughput".
- Floating-point prices; wall-clock reads inside the engine.
- Admin actions (halts) applied outside the sequenced stream.
- Kafka or a cloud queue on the microsecond path, or cross-region consensus per order.
- Market data via unicast to every subscriber.
- Active-active matching of one symbol in two regions.
- No kill switch, no price collars, no per-session throttles.
- ClOrdID dedupe only in gateway memory (a gateway failover turns a resend into a second order);
  no self-trade prevention.

## 14. Follow-up questions

1. Why single-threaded? Wouldn't using all cores be faster?
   <details><summary>Answer</summary>

   A book's operations are sequential by definition (each match depends on the previous state).
   Parallelism inside a book means locks, cache-line contention and nondeterministic ordering. A
   single thread on hot cache lines does a match step in well under a microsecond; you use more
   cores by partitioning symbols across threads and by pipelining I/O stages around the thread.

   </details>
2. The matching engine crashes. How do you recover and how long does it take?
   <details><summary>Answer</summary>

   The hot standby is already at the same sequence and takes over with a new epoch in under a
   second. If both are lost, load the last snapshot and replay the journal tail: 5 minutes of input
   at 21,400 msg/s is 6.4 M messages, 1–3 s of replay.

   </details>
3. How do you prevent two primaries?
   <details><summary>Answer</summary>

   A Raft-based control plane grants epochs; every sequenced message carries the epoch; downstream
   consumers reject older epochs (fencing). A primary that loses its standby's acks stops accepting
   orders instead of running unreplicated.

   </details>
4. A member's connection drops; they don't know whether their last order arrived.
   <details><summary>Answer</summary>

   On reconnect, session sequence numbers tell both sides what was received and they replay gaps.
   If the member resends the order, its ClOrdID was already used today, so it is rejected as a
   duplicate and the original's status is reported. This holds even if the gateway that received
   the original died: the used-ClOrdID set lives in the partition's engine as sequenced,
   snapshotted state, not in gateway memory.

   </details>
5. A market sell order arrives when the bid side is thin. What happens?
   <details><summary>Answer</summary>

   Without protection it would sweep down the book to absurd prices. Price collars convert market
   orders to limit orders at the band edge or reject them; trading pauses (LULD-style) halt the
   symbol if prices move beyond the band, and erroneous-trade rules allow busting clearly erroneous
   fills.

   </details>
6. How do you test a matching engine?
   <details><summary>Answer</summary>

   Property tests against a brute-force matcher (sort all orders, match naively) with invariants:
   book never crossed, quantities conserved, FIFO within a level. Then replay of production journals
   against the new build with byte-level output diffs, and a canary partition in production.

   </details>
7. How does a subscriber recover from a market data gap?
   <details><summary>Answer</summary>

   It detects the gap by sequence number, takes the missing packet from the B feed if available,
   else requests it from the retransmission server; if far behind, it loads the snapshot channel at
   sequence $s$ and applies the live feed from $s+1$, buffering live packets meanwhile.

   </details>
8. Could you run this exchange in the public cloud?
   <details><summary>Answer</summary>

   Post-trade, surveillance, market data distribution to non-colocated users and DR can run there.
   The matching core needs dedicated hardware, controlled network paths for equal access, and
   microsecond latency with low jitter; shared hosts and variable network paths make fairness hard
   to guarantee. Some venues explore cloud-hosted matching with special network arrangements, but
   the requirements don't change.

   </details>
9. How do you implement the opening auction?
   <details><summary>Answer</summary>

   Collect orders without matching during the pre-open, then compute the single price that maximizes
   executed volume (tie-breaks by imbalance and reference price). Example: buyers want 300 shares at
   up to 101, 200 at up to 100 and 400 at up to 99; sellers offer 200 from 98, 250 from 99 and 300
   from 100 upwards. At 99, 450 shares can trade; at 100, 500; at 101, 300: the price is 100. Then
   execute all crossing orders at that price, and switch to continuous matching. It is a different
   deterministic algorithm triggered by a sequenced "auction" message.

   </details>
10. Volume grows 10x. What changes?
    <details><summary>Answer</summary>

    Repartition so the busiest symbols get dedicated threads and machines (rebalancing only between
    sessions), split market data into more multicast groups, and enforce message-to-trade ratios per
    member. The busiest single book becomes the hard limit: at about 1 M msg/s and ~1 µs per message
    it saturates a core, and the 60% rule (section 10) allows only ~0.6 M msg/s, so a faster
    matching step, pricing and throttling of message traffic matter as much as hardware.

    </details>

### Variants to practice

1. **The venue replaces continuous matching with frequent batch auctions: every 100 ms each symbol clears at one uniform price.**

   <details><summary>What changes</summary>

   Price-time priority, the core rule of 6.1, disappears: orders in the same batch are treated as
   simultaneous, so arrival order at the sequencer only decides *which* batch an order joins, and a
   microsecond advantage is worth nothing inside the 100 ms window. The decision that flips is the
   matching algorithm: the engine accumulates orders, and at the batch boundary (a sequenced
   message, like the opening auction of follow-up 9) computes the volume-maximizing clearing price
   from the aggregated supply and demand curves, then allocates at the marginal price pro rata in
   integer shares with a deterministic remainder rule. For example, 10 shares for three equal orders
   are 3 each, and the last one goes to the lowest hash of order id and batch number, not to the
   earliest order, which would bring the speed race back. Work moves from per-message matching to a
   burst at every boundary across 8,000 symbols, so partitions are sized for the boundary, not the
   average. Market data becomes one result per symbol per batch, at most 80,000 updates/s, which
   ends the multicast bandwidth problem of section 2 and makes conflated distribution acceptable
   ([`networking`](../networking/)).

   </details>

2. **It is a 24/7 crypto exchange: retail users connect directly over the internet, and the exchange custodies their funds instead of sending trades to a clearing house.**

   <details><summary>What changes</summary>

   Colocation and equal cables are gone, so fairness is defined only at the sequencer and the
   latency SLO moves from microseconds to milliseconds, set by internet gateways. The decision that
   flips is pre-trade risk: every order must lock the user's funds, and a user's USD balance is
   shared by every USD-quoted book across partitions, so a per-partition credit slice is not enough.
   Either reserve funds in a balance partition through a sequenced message before the order reaches
   its matching partition, releasing the reservation on cancel or fill, or co-locate all books of a
   quote currency in one thread and accept its throughput ceiling; trades then post to an internal
   double-entry ledger ([`payment system`](17-payment-system.md) section 6.2). Market data goes to
   millions of WebSocket clients, the unicast fan-out section 2 called impossible at 2,000
   subscribers, so it is conflated per client and spread by a fan-out tier, and 24/7 operation
   removes the nightly window for snapshots and upgrades ([`messaging`](../messaging/)).

   </details>

3. **A regulator requires RPO = 0 and trading to resume within 30 s on the loss of the primary site; the second site is 50 km away.**

   <details><summary>What changes</summary>

   Section 6.4 replicates synchronously only inside the building and accepts a DR halt with
   reconciliation; both are now ruled out. The decision that flips is the sequencer's commit point:
   it must wait for the remote site's in-memory ack, and 100 km of fiber round trip is about 0.5 ms
   (light travels ~200 km per ms in glass), so every order gains ~0.5 ms against a 20 µs p50 budget.
   Pipelining keeps throughput intact, because the sequencer streams continuously and each order
   waits only for its own sequence number's ack, but the latency SLO must be rewritten; the delay is
   equal for every member, so fairness survives. Automatic failover between two sites needs a third
   location for the control-plane quorum, or a site partition becomes split brain
   ([`consensus`](../consensus/) section 10), and the standby site runs hot engines at the same
   sequence so promotion is an epoch bump, not a replay.

   </details>

4. **The exchange adds options: 1 million series, with market makers re-quoting thousands of series on every tick of the underlying.**

   <details><summary>What changes</summary>

   Fifty market makers each updating 10,000 series 100 times a second is 50M quote updates/s, 50x
   the 1M msg/s the design was sized for, nearly all of which never trade. The decision that flips
   is the unit of work and the partition key: a **mass quote** message replaces thousands of
   individual updates and must apply atomically, so every series of one underlying lives in one
   partition and a mass quote is one sequenced message. Market-maker protection becomes stateful
   risk inside that thread: when fills across a maker's series exceed a threshold within a window,
   the engine pulls all of that maker's quotes in the same deterministic step. Market data is the
   new bottleneck, so feeds are split by underlying and offered as top-of-book or conflated
   variants, and message-to-trade ratios become a pricing and throttling policy, the lever of
   follow-up 10 ([`partitioning`](../partitioning/), [`reliability`](../reliability/)).

   </details>

## 15. Real-world references

- **LMAX:** Martin Fowler, *The LMAX Architecture*, martinfowler.com, 2011: a single-threaded
  business logic processor handling about 6 million orders per second, in memory, with input
  journaling and replication around it, recovering by replay.
- **Disruptor:** Thompson, Farley, Barker, Gee and Stewart, *Disruptor: High performance alternative
  to bounded queues for exchanging data between concurrent threads*, LMAX technical paper, 2011.
- **Nasdaq protocols:** the public OUCH (order entry), ITCH (market data) and MoldUDP64 (sequenced
  UDP transport) specifications describe the binary, sequenced design used here.
- **FIX:** the FIX Protocol (FIX Trading Community): NewOrderSingle, ExecutionReport, session-level
  sequence numbers and resend requests.
- **Aeron Cluster** (Real Logic): an open-source Raft-based clustering layer built for low-latency
  replicated state machines such as matching engines.
- **State machine replication:** Fred Schneider, *Implementing Fault-Tolerant Services Using the
  State Machine Approach: A Tutorial*, ACM Computing Surveys, 1990.
- **Knight Capital:** SEC administrative proceeding against Knight Capital Americas, 2013 (the August
  1, 2012 incident).
- **Flash Crash:** CFTC-SEC joint report, *Findings Regarding the Market Events of May 6, 2010*, 2010.
- **Market design:** Budish, Cramton and Shim, *The High-Frequency Trading Arms Race: Frequent Batch
  Auctions as a Market Design Response*, Quarterly Journal of Economics, 2015; IEX's 350-microsecond
  speed bump, approved as part of its exchange registration in 2016.
- **Regulation:** SEC Rule 15c3-5 (Market Access Rule, 2010); the Limit Up-Limit Down plan (approved 2012, phased in from 2013).

Related designs: [`15-distributed-message-queue.md`](15-distributed-message-queue.md) (sequenced
logs), [`04-unique-id-generator.md`](04-unique-id-generator.md) (sequence numbers),
[`02-rate-limiter.md`](02-rate-limiter.md) (session throttles), [`17-payment-system.md`](17-payment-system.md)
(ledger-grade correctness).
