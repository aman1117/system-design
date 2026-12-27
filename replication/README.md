# Replication: copies that disagree, and how leaders, quorums, clocks and CRDTs reconcile them

In this folder you build replication from scratch: a single-leader log with followers that lag and
failovers that lose acknowledged writes, a Dynamo-style leaderless store with N/R/W quorums,
vector-clock siblings, sloppy quorums, hinted handoff, read repair and Merkle-tree anti-entropy,
the clocks that order events (Lamport, vector, hybrid logical), the CRDTs that let replicas
accept writes with no coordination at all (counters, registers, sets, and RGA for collaborative
text, compared with operational transformation), and the failure detectors that decide who is
alive in the first place (phi accrual and the SWIM membership protocol). Everything runs on a
simulated network with simulated time. No Cassandra, no Riak, no Yjs, no Consul, no library: it is
all plain C++, you see every line, and a check tests every claim.

> **Prerequisite:** [`../partitioning/`](../partitioning/) (the consistent-hashing ring that
> decides which N nodes hold a key; this folder reuses the idea in `leaderless.hpp`),
> [`../storage_engines/`](../storage_engines/) (the write-ahead log that single-leader replication
> ships), [`../databases/`](../databases/) (transactions and isolation, which replication lag
> quietly weakens). Next: [`../consensus/`](../consensus/) turns "the most up-to-date follower
> wins" into a protocol that cannot lose acknowledged writes. The maths needs high-school algebra and
> basic probability. Logarithms, the number $e$, and the exponential and normal distributions are
> explained in a sentence where they first appear; the
> [math repository](https://github.com/aman1117/math) teaches them from the start.
>
> **Used by:** [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md)
> (the whole Dynamo design), [`../interviews/04-unique-id-generator.md`](../interviews/04-unique-id-generator.md)
> (clocks, skew), [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md) (ordering,
> multi-device sync), [`../interviews/11-file-sync.md`](../interviews/11-file-sync.md) (offline
> edits and conflicts), [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md)
> (leader/follower logs, ISR, acks), [`../interviews/20-collaborative-editor.md`](../interviews/20-collaborative-editor.md)
> (CRDT vs OT), [`../interviews/25-distributed-cache.md`](../interviews/25-distributed-cache.md)
> (replica reads and failover).

<!-- maths -->
> **Maths for this module:** [The pigeonhole principle](https://github.com/aman1117/math/blob/main/counting/README.md#the-pigeonhole-principle) (why quorums overlap) · [Partial orders and happens-before](https://github.com/aman1117/math/blob/main/sets_orders/README.md#partial-orders-and-happens-before) (vector clocks) · [Merges that always agree](https://github.com/aman1117/math/blob/main/sets_orders/README.md#merges-that-always-agree) (CRDTs) · [Trees](https://github.com/aman1117/math/blob/main/graphs/README.md#trees) (Merkle trees) · [The fastest, the slowest, the k-th](https://github.com/aman1117/math/blob/main/distributions/README.md#the-fastest-the-slowest-the-k-th) (waiting for a quorum) · [Feedback, growth and epidemics](https://github.com/aman1117/math/blob/main/stochastic/README.md#feedback-growth-and-epidemics) (gossip) · [The normal distribution](https://github.com/aman1117/math/blob/main/distributions/README.md#the-normal-distribution) (failure detectors). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#replication).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `leader_follower.hpp` | Single-leader replication as a discrete-event simulation (`simulate`): a log with LSNs, followers with network delay and one apply thread, **async / semi-sync / sync** acks, a semi-sync timeout that degrades to async, replication stalls; `failover` counts lost acknowledged writes; lag anomalies and fixes (`read_your_writes` with an LSN token, `monotonic_reads`, `consistent_prefix`); statement vs row logs; `bootstrap_follower`. |
| `leaderless.hpp` | A Dynamo-style `Cluster` on a simulated network: ring with virtual nodes, per-call **N/R/W**, vector-clock `Version`s and **siblings**, **sloppy quorum + hinted handoff**, **read repair**, Merkle `anti_entropy`; `pbs_consistency` (PBS), its closed form, `cluster_consistency`, `write_availability`. |
| `merkle.hpp` | `MerkleTree` (build, O(depth) `update`) and `diff`, which counts every hash and key sent. |
| `clocks.hpp` | `SkewedClock`, `LamportClock`, vector clocks (`vc_compare`), the hybrid logical clock `HLC`, `random_history` with brute-force `happens_before_matrix`, `lww_lost_writes`. |
| `crdt.hpp` | `GCounter`, `PNCounter`, `LWWRegister`, `MVRegister`, `ORSet`; the sequence CRDT **`RGA`**; `ot_transform` for comparison; `gossip_rounds`. |
| `membership.hpp` | Failure detection: **`PhiAccrual`** (sliding window, normal fit, `phi`, `timeout`, Akka's margins) vs `FixedTimeout` on `heartbeat_link` streams with jitter, loss and GC pauses, scored by `detector_run`; **`Swim`**: ping, ping-req via k helpers, suspicion with incarnation numbers (`overrides`), infection-style piggybacking, round-robin `ProbeOrder`; `detection_run`, `false_positive_run` and the closed forms they are checked against. |
| `sim.hpp` | Simulated time: the queue of "at time t, do this" entries that `leaderless.hpp` and `membership.hpp` run on. Nothing sleeps. |
| `leader_follower.cpp`, `leaderless.cpp`, `merkle.cpp`, `clocks.cpp`, `crdt.cpp`, `membership.cpp` | The programs: each one shows the header with the same name at work. |
| `replication_check.cpp` | 48 checks in about a second against brute force, closed forms and invariants. 10 of them are **negative controls**: a version that is broken on purpose must fail. |
| `quorum_visual.cpp` | Message-by-message walkthrough: a W=2 write with a node down, hinted handoff, a missed write, an R=2 read that repairs it. |
| `make_figures.cpp` → `images/` | Draws the 11 figures below from the module's own simulations (~4 s). |

### Suggested order

1. Read sections 1–2. Run `./run replication/leader_follower`: compare the slow follower's lag with
   the others, then the lost writes per replication mode.
2. Read sections 3–4, with `failover` and `read_your_writes` in `leader_follower.hpp` open.
3. Read sections 5–6. Run `./run replication/quorum_visual` and press Enter through the five
   steps: one write, one handoff, one repair.
4. Read sections 7–8. Run `./run replication/leaderless` and `./run replication/merkle` (~2 s).
5. Read sections 9–10 with `./run replication/clocks`, then 11–12 with `./run replication/crdt`.
6. Read sections 13–14. Run `./run replication/membership`: phi vs fixed timeouts on two links, one
   SWIM protocol period message by message, a paused member that refutes its suspicion, and SWIM's
   scaling.
7. Run `./run replication/replication_check` (about a second): every claim so far, checked.
8. Read sections 15–18, then answer the interview questions out loud and do the exercises.

Redraw the pictures with `./run replication/make_figures` (~4 s). Run everything from the repo root;
`./run` builds a program first if it needs to. On Windows, type `.\run.ps1` instead of `./run`. Every
number below was printed by these programs or plotted by `make_figures.cpp` with fixed seeds; rerun
them and you get the same numbers. Where a figure and a program run the same experiment with
different seeds or sizes (e.g. the failover losses: 1,016 and 803 in the figure, 1,030 and 810 in
`leader_follower.cpp`), the text quotes the figure.

**Symbols, for looking back.** Each one is explained where it first appears. The sections follow
different papers, so a few letters are used twice.

| Symbol | Meaning |
|---|---|
| $a$, $n$ | the probability that one copy is up, and the number of copies (section 1); $n$ is also the number of nodes (5), keys (8) or group members (14) |
| $P(\dots)$, $E[\dots]$ | the probability of an event; the average of a random number |
| $\lambda$ (lambda) | write rate: writes per second or per ms (sections 2, 3); in section 14, a multiplier you choose |
| $c$, $\rho = \lambda c$ (rho) | time to apply one write; share of the time that a follower's apply thread is busy (2) |
| $N$, $R$, $W$ | copies of a key, replies a read waits for, acks a write waits for (6–8) |
| $s$, $G$ | spread of the clock offsets, mean gap between two writes (5) |
| $p$, $q$ | probability that a node is down (8); probability that a message arrives (14) |
| $d$, $D$ | number of keys that differ, depth of the Merkle tree (8) |
| $a \to b$ | event $a$ happened before event $b$ (9) |
| $l$, $c$ | the two parts of a hybrid logical clock: largest wall time seen, and a counter (9) |
| $\varphi$ (phi), $\mu$ (mu), $\sigma$ (sigma) | suspicion level; mean and standard deviation of the time between two heartbeats (14) |
| $k$ | how many helpers a SWIM member asks (14); how many nodes are up in the binomial formula (8) |

---

## 1. Why replicate, and why copies disagree

You keep copies on several machines for **durability** (a disk dies; 3 copies is HDFS's default
replication factor, and RF 3 is standard practice for Cassandra keyspaces and Kafka topics, although
neither defaults to it: Kafka's `default.replication.factor` is 1, and each Cassandra keyspace
declares its own), **availability** (a node is rebooted; others serve),
**latency** (a copy near the user: ~1 ms in-zone vs ~70–150 ms across an ocean) and **read
throughput** (followers serve reads). How much availability? Say each replica is up with probability
$a = 0.99$, independently of the others. One replica is down with probability $1 - a = 0.01$, all $n$
are down at the same moment with probability $(1-a)^n$, and in every other case at least one is up:
$1 - (1-a)^n$, which is 0.9999 for two replicas and 0.999999 for three. The catch is *independently*:
a shared rack switch, region control plane or buggy binary correlates failures, which is why Aurora
(section 15) spreads 6 copies over 3 zones.

A write reaches one machine first; until it reaches all, some copies are old. Every design here
answers three questions: **who accepts writes** (one leader, several, any replica), **when is a
write acknowledged** (one copy, a quorum, all), and **what happens on conflict** (impossible, detected
and resolved, or merged by construction with CRDTs).

```mermaid
flowchart LR
    subgraph SL["Single leader"]
        C1["clients"] --> L1["leader"]
        L1 -->|"log"| F1["follower"]
        L1 -->|"log"| F2["follower"]
    end
    subgraph ML["Multi-leader"]
        C2["clients EU"] --> LA["leader EU"]
        C3["clients US"] --> LB["leader US"]
        LA <-->|"async, conflicts"| LB
    end
    subgraph LL["Leaderless"]
        C4["client or coordinator"] --> R1["replica"]
        C4 --> R2["replica"]
        C4 --> R3["replica"]
    end
```

| Architecture | Conflicts | Pros | Cons | Use when |
|---|---|---|---|---|
| **Single leader** | none: the leader orders writes | simple; strong reads possible | write bottleneck; failover hazards | the default: PostgreSQL, MySQL, Kafka partitions, Raft groups |
| **Multi-leader** | yes, resolved later | local writes per region; offline | conflict resolution is hard | multi-region active-active, offline apps, co-editing |
| **Leaderless** | yes (concurrent writes) | no failover; tunable N/R/W | weaker than it looks (section 6) | high write availability: Dynamo, Cassandra, Riak |

## 2. Single-leader replication: one log, many followers

**The problem.** Replicas that apply the same writes in different orders diverge. So one node, the
**leader**, appends every write to a log numbered by **log sequence numbers (LSNs)**; followers
apply it in LSN order. A follower at LSN $k$ holds exactly the leader's state as of $k$:
consistent, if old.

| Mode | Leader acks when | Lost on leader crash | Write latency | Write availability |
|---|---|---|---|---|
| **Async** | its own log has it | everything not yet shipped | lowest | any follower may be down |
| **Semi-sync** (MySQL) / quorum commit (PostgreSQL `ANY 1 (...)`) | one follower *received* it | nothing, if you promote that follower | + RTT to the fastest follower | blocks if none answers (MySQL then falls back to async after a timeout) |
| **Sync (all)** | every follower has it | nothing | + RTT to the *slowest* | blocks if any follower is down |

`simulate` (`leader_follower.hpp`) models this. Writes arrive at random moments with a fixed average
rate (a Poisson process). Each follower receives entry $i$ after 0.5 ms + Exp(1 ms), but never before
entry $i-1$, and applies it with one thread at ~0.3 ms each. **Exp(1 ms)** is an *exponential* random
time: usually short, sometimes long, 1 ms on average. It lasts longer than $t$ ms with probability
$e^{-t}$, where $e = 2.718\dots$ is a fixed number like π: 37% for 1 ms, 0.7% for 5 ms.

```cpp
// leader_follower.hpp, simulate(): one entry at one follower
double arrive = commit + network_delay();
last_recv = std::max(last_recv, arrive);                                      // the log arrives in order
last_apply = std::max(last_apply, last_recv) + cost * rng.uniform(0.5, 1.5);  // one apply thread
...
// semi-sync: wait for the first follower, but after the timeout answer "OK" anyway
run.ack.push_back(std::min(first + back, commit + o.semisync_timeout_ms));
```

At 1,000 writes/s with three followers, async adds 0 ms, semi-sync 2.39 ms p50 / 6.4 ms p99, and
sync-all 4.2 ms p50 / 9.47 ms p99. (**p50** is the median: half of the writes are faster. **p99** is
the time that 99 of 100 writes beat.) Waiting for the slowest of $n$ is the tail amplification of
[`../estimation/`](../estimation/), and you can predict it. Start three Exp(1 ms) delays together. With
three running, the first one ends three times as soon: after 1/3 ms on average. Then two are left
(1/2 ms more), then one (1 ms more). So the fastest takes 0.33 ms and the slowest 1/3 + 1/2 + 1 =
1.83 ms. Add 0.5 ms for the way there and 0.5 ms + Exp(1 ms) for the ack: 2.3 ms on average for
semi-sync and 3.8 ms for sync-all. Entries that must wait for the one before them add a few tenths of a
millisecond.

**A dynamic synchronous set: Kafka's ISR.** "Sync to all" blocks on one slow follower; "sync to
one" can lose a write if that follower dies too. Kafka's middle path: the leader keeps an
**in-sync replica set** (followers caught up within `replica.lag.time.max.ms`, 30 s in recent
versions), an `acks=all` write is acknowledged once every *current* ISR member has it, a lagging
follower is dropped from the ISR instead of blocking writes, and `min.insync.replicas` (2 with
replication factor 3 is the usual setting) refuses writes rather than accept them on a single
copy. Only ISR members may become leader unless you enable unclean election (off by default since
0.11), which trades acknowledged writes for availability exactly like section 3's async failover.
The full model, with measured losses per `acks` setting, is in
[`../messaging/`](../messaging/) section 9. **Chain replication** (van Renesse & Schneider, OSDI
2004) is the other classic: writes enter the head and flow down a chain, the tail acknowledges and
serves reads, so reads are strongly consistent and each node sends each write once; a slow node
stalls the whole chain, and a configuration service must splice out failed nodes.

**Log formats.** **Statement-based** (ship the SQL) is compact but `NOW()`, `RAND()` and
auto-increment diverge on replay (MySQL's default became row-based in 5.7.7). **Physical WAL
shipping** (PostgreSQL streaming replication) is exact but ties leader and followers to one
storage version, which complicates rolling upgrades. **Logical row-based** (MySQL row binlog,
PostgreSQL logical decoding) is deterministic, version-independent and feeds change data capture.
The check replays 50 workloads that use `RAND()`/`NOW()`: statement-based followers diverge
**50/50** times, row-based followers match **50/50**. **Trigger-based** (triggers write changes
to a side table that an external process ships, as in Slony or Bucardo) is the most flexible
(filter, transform, replicate across database products) and the slowest and most fragile; today
it mostly survives in migration tooling.

**Adding a follower** without stopping writes: take a consistent snapshot at log position $s$
(binlog coordinates/GTID set, or `pg_basebackup`'s start LSN), copy it, replay the log from
$s + 1$, then serve. `bootstrap_follower` is those steps; the check restores from a random LSN in
50 workloads and always matches the leader. Kafka followers, Raft snapshots
([`../consensus/`](../consensus/)) and CDC into a search index use the same snapshot + offset idea.

### Replication lag is a queue

![Replication lag CDF and lag vs write rate](images/replication_lag.svg)

**What to look at:** left, lag (apply time − commit time) at 1,000 writes/s: the normal
followers have p50 2.3 ms and p99 6.4–6.8 ms; follower 0, with a 2.5× slower apply thread, has
p50 4.3 ms and p99 11.2 ms. Right, as the write rate rises, the normal follower (capacity ~3.3
writes/ms) stays bounded (p99 6.0 → 13.7 ms from 0.5 to 3.1 writes/ms). The slow follower
(capacity ~1.3 writes/ms) has p99 10.8 ms at 1.0 writes/ms, then **1,066 ms** at 1.5 and 3.0 s at
2.0 within a 6-second run, still growing.

Lag is a queue. Its **utilization** $\rho = \lambda c$ (write rate $\lambda$ × apply cost $c$) is the
share of the time that the apply thread is busy. The slow follower needs $c$ = 0.75 ms per write: at
1.0 writes/ms $\rho = 0.75$ and lag stays at a few ms. At $\rho > 1$ it is unbounded: every second
brings $\rho$ seconds of work, so lag grows by $\rho - 1$ seconds per second. At 2.0 writes/ms
$\rho = 2.0 \times 0.75 = 1.5$, and after 6 seconds the lag is $0.5 \times 6$ = 3 s, as in the figure.

So production lag is bimodal: milliseconds, then minutes during a backfill, a migration, a long
transaction on the replica, or a single-threaded apply behind a multi-threaded leader (why MySQL
added parallel replica apply). **Alert on lag and on its slope**: linear growth means $\rho > 1$.

**When not to use single-leader:** writes that must be local in several regions (multi-leader or
leaderless), or a partition whose write rate exceeds one machine (partition first:
[`../partitioning/`](../partitioning/)).

## 3. Failover: where acknowledged writes go to die

**The problem.** The leader dies. Someone must **detect** it (a heartbeat timeout: too short and a
GC pause triggers a needless failover, too long and you are down for the whole timeout),
**choose** a new leader (ideally the most up-to-date follower) and **reconfigure** clients and
followers, fencing the old leader so it cannot keep accepting writes. The classic hazards:

| Hazard | What happens |
|---|---|
| **Lost acknowledged writes** | async: the client got "OK" but the write was only on the dead leader (`failover()`) |
| **Wrong leader** | a lagging follower is promoted over a more up-to-date one (`Promote::Random`) |
| **Split brain** | the old leader was only partitioned and keeps accepting writes; fence with epochs ([`../consensus/`](../consensus/)) |
| **Reused IDs** | the new leader's auto-increment is behind and reissues IDs other systems still hold (DDIA recounts a GitHub incident that exposed private data this way) |
| **Flapping** | the timeout fires on a slow-but-alive leader, repeatedly |

```mermaid
sequenceDiagram
    participant C as Client
    participant L as Leader (US-East)
    participant F as Follower (US-West)
    participant O as Failover manager
    C->>L: write x=1 (LSN 101)
    L-->>C: OK (async: acked before shipping)
    L--xF: LSN 101 never arrives (link down)
    O->>L: heartbeat
    Note over O: no reply for the timeout
    O->>F: promote to leader (has LSN 100)
    C->>F: read x
    F-->>C: x is missing, an acked write is lost
    Note over L: when L returns it holds LSN 101<br/>that the new leader never saw
```

![Lost writes at failover and the cost of durability](images/failover_tradeoff.svg)

**What to look at:** left, the leader-to-follower link stalls for the x-axis duration, then the
leader dies and the most up-to-date follower is promoted, at 1,000 writes/s. **Async** loses
almost exactly *write rate × stall*: 112 writes for a 100 ms stall, 1,016 for 1 s, 2,079 for 2 s.
**Semi-sync with a 200 ms timeout** loses nothing for a 100 ms stall, then 44 for 250 ms and 803
for 1 s: after the timeout it silently becomes async. **Semi-sync without a timeout** and **sync**
lose nothing (the two lines overlap at 0), because during the stall writes are simply not
acknowledged: the client sees a write outage instead of data loss. Right, the latency price paid
on every normal write: semi-sync p99 6.4 ms, sync-all p99 9.5 ms, async 0.

The formula behind the left panel:

```math
\text{acked writes lost} \approx \lambda \times \text{unreplicated window}
```

At 1,000 writes/s and the 43 s partition of the GitHub 2018 incident (section 15), that is
1,000 × 43 = 43,000 writes. The choice is not "lose data or not"; it is **"during a partition,
lose writes or reject writes"**: exactly the C-vs-A choice that [`../consensus/`](../consensus/)
formalizes as CAP.

**Wrong leader, measured.** In the check, followers 1 and 2 sit in a remote data center whose link
stalls for 600 ms, while follower 0 keeps up; semi-sync keeps acking via follower 0. Promoting
the most up-to-date follower loses 0 writes; promoting a random one loses **up to 575**. That is
why Raft's election restriction (a candidate needs a log at least as up-to-date as a majority's)
exists: it makes "promote the most up-to-date" a protocol rule rather than a hope.

**When not to automate failover:** across regions, many teams require a human to approve the
promotion, because a 43-second network blip should not move the primary across a continent
(after the 2018 incident GitHub said it would configure its failover tooling to stop promoting
primaries across regional boundaries). Within a region, with a consensus-based manager and
fencing, automate it.

## 4. Replication lag anomalies, and the client-side fixes

**The problem.** Reads go to followers to scale. Followers lag. With asynchronous replication,
"eventual consistency" means "the follower will catch up at some point", and until then users see
three distinct anomalies. Each has a precise fix, and each fix has a cost.

![Read-your-writes, monotonic reads and consistent prefix](images/lag_anomalies.svg)

**What to look at:** all three panels use the same async run (3 followers, 1,000 writes/s, one
slow follower). Left, **read-your-writes**: a user reads from a random follower right after their
own write is acknowledged. At 0 ms 100% of those reads are stale, at 2 ms 70%, at 4 ms 25%, at
8 ms 2%. With an **LSN token** (the client remembers the LSN of its last write; the router only
uses followers that have applied it, else the leader) staleness is **0** at every delay; the
price is the dashed line: 37% of reads go to the leader at 2 ms, 1.3% at 4 ms. Middle,
**monotonic reads**: two reads by the same user hit different followers and the second shows an
*older* state 22% of the time at a 0 ms gap, 7.6% at 2 ms; pinning each user to one follower
(`hash(user) % n`) makes it **0**. Right, **consistent prefix**: a question and its answer are
written to two partitions with independent 5 ms mean lag; 11% of observers reading shortly after
the answer see it without the question. Writing both into one partition (one ordered log) makes it
**0**.

| Anomaly | What the user sees | Fix | Cost of the fix |
|---|---|---|---|
| **Read-your-writes** (read-after-write) | "I posted a comment and it disappeared" | read your own recent writes from the leader (e.g. for 1 minute after a write); or pass a **write token** (LSN, GTID, MongoDB `afterClusterTime`) and route to a replica that has applied it | load shifts to the leader right after writes; cross-device needs the token in a shared session |
| **Monotonic reads** | "the comment appeared, then vanished on refresh" | sticky routing: the same user always reads the same replica; or the client sends the highest LSN it has seen | uneven load; if the sticky replica dies you need the LSN fallback anyway |
| **Consistent prefix** | "the answer appears before the question" | causally related writes go to the same partition (one log); or track causal dependencies (section 9) | constrains partitioning; dependency tracking costs metadata |

```cpp
// leader_follower.hpp, read_your_writes()
if (lsn_token) {
    std::vector<i64> fresh;
    for (i64 g = 0; g < run.n_followers(); ++g)
        if (run.applied_lsn(g, t) >= lsn) fresh.push_back(g);
    if (fresh.empty()) {  // nobody has my write yet: read from the leader
        ++to_leader;
        continue;
    }
    f = rng.choice(fresh);
}
```

These three are the **session guarantees** of the Bayou project (Terry et al., 1994). Together
with "writes follow reads" and "monotonic writes" they give you causal consistency *within one
session* at almost no cost, which is why they are the first thing a principal engineer asks for
before paying for linearizability.

**When not to bother:** if the data is not user-visible right after a write (analytics, feeds
ranked minutes later), plain eventual consistency is fine. If invariants span users (a bank
balance, a seat that must not be sold twice), session guarantees are not enough: you need the
leader, a consensus read ([`../consensus/`](../consensus/)) or a transaction
([`../databases/`](../databases/)).

## 5. Multi-leader replication and conflict resolution

**The problem.** A single leader in Virginia makes every Frankfurt write pay a ~90 ms round
trip, and a phone in airplane mode cannot write at all. Multi-leader replication accepts writes
locally in each region (or device) and replicates asynchronously; every offline-capable app and
collaborative editor works this way. The price: **two leaders can accept conflicting writes to
the same item**, discovered only after both clients were told "OK".

Topology matters: in circular or star topologies one failed node cuts the flow of writes, and
in all-to-all topologies messages can overtake each other (an update arrives before the insert
it modifies). Version vectors (section 9) tell a leader what it must wait for.

**Conflict handling, in order of preference:**

| Strategy | How | Cons | Use when |
|---|---|---|---|
| **Avoid** | all writes for a record go to its "home" leader | fails over badly when the home region is down | multi-region SaaS: a home region per tenant |
| **Last-writer-wins** | keep the largest timestamp | **silently drops writes** (below) | caches, "latest state" values |
| **Keep siblings** | version vectors detect concurrency; the app merges | every reader handles siblings | Dynamo's cart, Riak, CouchDB |
| **CRDT merge** | types whose merge commutes (section 11) | only data that fits; metadata | counters, sets, text |
| **Custom logic** | on-write/on-read handlers | hard to test; silent bugs | a natural domain rule (max bid) |

### Last-writer-wins loses writes, and the math says how many

LWW (Cassandra's per-cell default) always converges, but "last" is decided by the wall clock of
whichever node stamped the write. `lww_lost_writes` (`clocks.hpp`) sends **causally ordered** writes
(each client read the previous value) through 5 nodes with clock offsets spread over `skew` ms and
counts writes discarded because an earlier write carries a later stamp, after the client got "OK".

![Last-writer-wins lost writes vs clock skew](images/lww_skew.svg)

**What to look at:** the fraction of writes lost depends only on the ratio skew / gap (each point
is the mean over 40 random draws of the five node offsets; a single draw can be off by 2× or
more, depending on how far apart the offsets happen to land). With one write every 10 ms, a 1 ms
skew loses 1.25% of writes, 10 ms loses 11%, 100 ms loses 49%; with one write every second, the
same 1.25% needs 100 ms of skew. The curves are the same curve shifted by 10×, and the dashed
lines (the formula below) sit on them while skew ≪ gap. A hot key written every millisecond (a
counter, a "last seen" field) loses **about 11% of its writes with 1 ms of skew**, which is inside
normal NTP error. A cold key written once an hour is practically safe.

Where does the formula come from? Take a clock spread $s$ that is small against the mean gap $G$
between two writes, and look at one write and the next:

1. They land on different nodes with probability $1 - \frac{1}{n}$.
2. Let $o_1$ and $o_2$ be the clock offsets of the two nodes, and $D = o_1 - o_2$ how far the first clock
   is ahead of the second. The second write can only lose if $D > 0$. Two random points on a segment of
   length $s$ are $s/3$ apart on average, and half of the time the first clock is the one ahead. So "how
   far ahead, or 0 if it is behind", $D^+ = \max(0, D)$, is $s/6$ on average: $E[D^+] = s/6$.
3. The second write loses if it comes less than $D^+$ after the first. An exponential gap with mean $G$
   is shorter than $x$ with probability $1 - e^{-x/G}$, which is almost $x/G$ when $x$ is small against
   $G$ (for $x/G = 0.1$ it is 0.095). So the probability is about $D^+/G$.

Multiply:

```math
P(\text{lost}) \approx \left(1 - \frac{1}{n}\right) \cdot \frac{s}{6\,G}
```

Averaged over the figure's 40 offset draws at $s/G = 0.1$, the simulation measures 1.25%; the
formula gives $0.8 \times 0.1 / 6 = 0.0133$, or 1.33%. (`./run replication/clocks` prints the same
experiment averaged over 20 other draws: 1.22% at 1 ms skew and 10 ms gaps.) The check's negative
control: skew 0 loses 0.0%, skew 20 ms with 10 ms gaps loses 27.6% (one draw).

**When LWW is fine:** values written once (a unique key per event) or "latest state" where a lost
intermediate value is harmless (cache, heartbeat). **When not:** a lost update is a lost dollar,
message or edit.

## 6. Leaderless replication: N, R, W

**The problem.** Single-leader failover is slow and dangerous (section 3), and the leader is a
choke point. Amazon's Dynamo (2007) dropped the leader: any replica accepts a write. A key is
stored on the first $N$ distinct nodes clockwise from `hash(key)` on a ring
([`../partitioning/`](../partitioning/)); a client (or a coordinator acting for it) sends each
write to all $N$ and waits for $W$ acks, and each read to all $N$ and waits for $R$ replies.

**The quorum condition.** If $R + W > N$, every read quorum overlaps every write quorum. Take $N = 3$
and $R = W = 2$: the two quorums have 4 members together, but there are only 3 nodes, so at least one
node is in both (the pigeonhole principle). In general they share at least $R + W - N \ge 1$ node. That
node has the latest acknowledged write, and version numbers tell the reader which reply is newest.

```mermaid
sequenceDiagram
    participant Cl as Client
    participant Co as Coordinator
    participant A as Replica A
    participant B as Replica B
    participant C as Replica C
    Cl->>Co: put(k, v), N=3, W=2
    Co->>A: store v
    Co->>B: store v
    Co->>C: store v
    A-->>Co: ack
    B-->>Co: ack
    Co-->>Cl: OK after 2 acks
    Note over C: C may still be old for a while
    Cl->>Co: get(k), R=2
    Co->>B: read
    Co->>C: read
    B-->>Co: v (new clock)
    C-->>Co: old value (old clock)
    Co-->>Cl: v, the newest by vector clock
    Co->>C: read repair: store v
```

`Cluster::put` sends to every target and runs the simulated network until $W$ acks arrive; the
other messages stay in flight and land later.

| Configuration (N=3) | Reads | Writes | Tolerates for reads / writes | Use when |
|---|---|---|---|---|
| R=2, W=2 | 2 replies | 2 acks | 1 node down / 1 node down | the balanced default (Dynamo's typical (3,2,2)) |
| R=1, W=3 | fast, 1 reply | slow, all 3 | 2 down / 0 down | read-heavy, rare writes |
| R=3, W=1 | slow | fast | 0 down / 2 down | write-heavy, rare reads, needs strong reads sometimes |
| R=1, W=1 | fast | fast | 2 / 2 | caches, metrics: staleness acceptable (section 7) |

The check runs 300 read-modify-write cycles through a 5-node cluster: with R=2, W=2 and with R=1,
W=3, **0** reads miss the latest write; with R=1, W=1 (R + W = N), **74 of 300** do.

**Watch it happen:** `./run replication/quorum_visual` prints every message. An excerpt of
step 5, where replica D missed a write while it was down:

```
  t=  85.95 ms  coordinator -> C: read cart:alice
  t=  85.95 ms  coordinator -> D: read cart:alice
  t=  85.95 ms  coordinator -> A: read cart:alice
  t=  88.02 ms  D -> coordinator: cart:alice = [['book']@{C:1}]
  t=  89.43 ms  C -> coordinator: cart:alice = [['book', 'pen']@{C:2}]
  t=  89.43 ms  coordinator -> D: READ REPAIR cart:alice=[['book', 'pen']@{C:2}]
  t=  89.43 ms  get cart:alice: OK -> [['book', 'pen']@{C:2}]
```

The stale replica answered first. Because R=2, the coordinator waited for a second reply, saw
that `{C:2}` dominates `{C:1}`, returned the new cart and repaired D in the same breath.

### Why R + W > N is still not linearizable

1. **Sloppy quorums** (section 8): the $W$ acks may come from outside the home set.
2. **A write concurrent with reads.** The write has reached 1 of 3 replicas; reader 1 (R=2) sees
   the new value, reader 2 a moment later hits the other two and sees the old one: new → old,
   which linearizability forbids. The fix is for readers to write back before returning (the ABD
   algorithm): synchronous read repair.
3. **Failed writes are not rolled back:** with 1 of 2 acks the client gets an error, but that
   replica keeps the value and later reads may see it.
4. **A replica with the new value dies** and is rebuilt from a stale one.
5. **LWW with skewed clocks** (section 5) discards a write a quorum acknowledged.

Leaderless quorums give **tunable, probabilistic** freshness; for linearizability use consensus
([`../consensus/`](../consensus/)); section 7 says how fresh "probabilistic" is.

**When not to use leaderless:** you need transactions, uniqueness or conflict-free
read-modify-write (use a leader per partition), or cannot operate repair (section 8) well.

## 7. Probabilistically bounded staleness: how eventual is eventual?

**The problem.** "Eventually consistent" has no deadline in its definition. Bailis et al. (VLDB
2012) asked the operational question: "if I read $t$ ms after a write committed, what is the
probability that I see it?" Their WARS model treats each message as a random latency: **W**rite
to replica $i$, **A**ck back, **R**ead request, **S**end of the reply. The write commits when the
$W$-th ack arrives; the read uses the first $R$ replies; it is consistent if any of those replicas
had received the write before serving the read. `pbs_consistency` (`leaderless.hpp`) is that model by
Monte Carlo: draw all the latencies at random, see whether the read finds the write, repeat a few
thousand times, and count.

![PBS: probability of a consistent read vs time since commit](images/pbs_staleness.svg)

**What to look at:** left, every hop exponential with mean 1 ms. **R=1, W=1** returns the write
75.2% of the time if the read starts the instant the write commits, 91.1% after 1 ms, 97.4%
after 2 ms, 99.4% after 4 ms. **R=1, W=2** starts at 91.2%; **R=2, W=1** at 96.2% and
reaches 99.6% after 1 ms. The dashed lines (R + W > N) are at 100% for every $t$. Right, a
heavy-tailed (**Pareto**) latency: most messages are fast and a few are very slow. A message takes
longer than $x$ ms with probability $(0.5/x)^{1.5}$, so the average is 1.5 ms, but 1 message in 1,000
takes more than 50 ms. R=1, W=1 starts *higher* (89.8%, because most writes land fast) but converges
*slower*: still only 99.0% after 10 ms, because a write stuck behind a slow message stays invisible
for a long time. Your staleness is decided by your tail latency, not your median.

**A closed form to check against.** Without background propagation, only the $W$ acked replicas ever
get the write. Count the ways to miss them. With $N = 5$, $W = 2$ and $R = 2$ there are 10 ways to pick
the 2 replicas that a read asks, and 3 of the 10 avoid both copies of the write. So a read that picks
at random is stale with probability 3/10. In general, $\binom{N}{R}$ (read "N choose R") is the number
of ways to pick $R$ things out of $N$:

```math
P(\text{stale}) = \frac{\binom{N-W}{R}}{\binom{N}{R}}
\qquad\text{here:}\quad \frac{\binom{3}{2}}{\binom{5}{2}} = \frac{3}{10}
```

so $P(\text{consistent}) = 0.700$; the Monte Carlo measures 0.702. And the model agrees with the
real `Cluster` (which sends real simulated messages): for N=3, R=1, W=1, $t$ = 0.5 ms the model
gives 0.849 and the cluster 0.839. The gap of 0.010 is chance: a share near 0.85 that is measured on
1,500 trials has a typical error of $\sqrt{0.85 \times 0.15 / 1500} = 0.009$. That is the check
"PBS model == cluster == closed form".

The paper's conclusion, for the production latency distributions it studied, was that partial
quorums are usually consistent within a short window, which explains why operators run R=W=1 for
many workloads and are rarely bitten. The lesson for design reviews: **state staleness as a
probability at a time** ("99.4% of reads 4 ms after a write see it"), measure it in production by
sampling, and buy more with R/W only where the product needs it.

## 8. Repairing divergence: sloppy quorums, hinted handoff, read repair, anti-entropy

Leaderless replicas drift apart whenever a write misses a replica. Three mechanisms, at three
time scales, bring them back.

### Sloppy quorum and hinted handoff (seconds to hours)

**The problem.** With a strict quorum, if 2 of a key's 3 home nodes are unreachable, writes with
W=2 fail, even though the cluster has dozens of healthy nodes. For a shopping cart, Amazon
decided a failed "add to cart" was worse than a temporarily misplaced one. A **sloppy quorum**
accepts the write on the next healthy nodes clockwise on the ring, each storing it with a
**hint** ("this belongs to A"). A background task hands it to A when A is back, then deletes the
local copy (steps 2–3 of `quorum_visual.cpp`).

![Write availability: strict vs sloppy quorum](images/quorum_availability.svg)

**What to look at:** each node is independently down with the x-axis probability $p$. A strict quorum
with N=3, W=2 succeeds when at least 2 of the 3 home nodes are up. At $p = 0.1$, all three are up with
probability $0.9^3$ = 0.729, and exactly two with probability $3 \times 0.9^2 \times 0.1$ = 0.243 (there
are 3 ways to choose the one that is down): together 0.972. In general, add up the cases with
$k = W, \dots, N$ nodes up; this is the **binomial** formula:

```math
P(\text{write succeeds}) = \sum_{k=W}^{N} \binom{N}{k}\,(1-p)^k\,p^{N-k}
```

It gives 0.896 at $p = 0.2$ and 0.500 at $p = 0.5$. The simulated points at 0.1, 0.2 and 0.5 are 0.972,
0.890 and 0.500: they sit on the dotted lines, which are the formula. W=3 is much worse: 0.729 at 0.1
and 0.512 at 0.2 (simulated: 0.725 and 0.501). A sloppy quorum on a 10-node ring only needs any 2
healthy nodes: 1.000 up to $p$ = 0.3, and 0.99 even at 0.5.

The price: a sloppy write's acks may come from nodes no strict read will ask, so **R + W > N no
longer guarantees overlap** until the hints are delivered. Cassandra stops collecting hints for a
node after it has been down longer than `max_hint_window` (3 hours by default); after that only
read repair and anti-entropy can fix it. Riak lets clients demand primary replicas (`pr`/`pw`);
in Cassandra, hints count toward the consistency level only at `ANY`.

### Read repair (on every read)

When a read sees replies with different versions, the coordinator writes the newest version back
to the stale replicas (the excerpt in section 6). It is free for hot keys and useless for keys
nobody reads. The check makes replica A miss a write, reads with R=3, and verifies A is repaired
(`A had ['old'], now ['new']`). `Cluster::on_read_reply` also repairs replicas whose reply arrives
*after* the client has its answer, as the Dynamo paper describes.

### Anti-entropy with Merkle trees (hours to days)

For keys nobody reads, a background job compares replicas. Comparing every key costs $O(n)$ per
replica pair every run. A **Merkle tree** hashes the key space hierarchically: leaf $i$ is the
hash of all (key, value) pairs whose key hashes into bucket $i$, each inner node hashes its two
children, the root summarizes the whole replica. Two replicas compare roots; if they differ they
descend only into differing children:

```cpp
// merkle.hpp, diff()
std::vector<std::size_t> frontier = {0};
for (int level = 0; level <= a.depth && !frontier.empty(); ++level) {
    ++d.rounds;
    d.hashes += frontier.size();
    std::vector<std::size_t> next;
    for (const std::size_t i : frontier) {
        if (a.node(level, i) == b.node(level, i)) continue;  // everything below i is equal
        if (level == a.depth) next.push_back(i);
        else next.insert(next.end(), {2 * i, 2 * i + 1});
    }
    frontier = std::move(next);
}
```

With $d$ differing keys and depth $D$, at most $1 + 2dD$ hashes cross the network, in $D + 1$
round trips, then only the keys in differing leaves. Why: the first round sends 1 hash, the root.
Each differing key makes one node per level differ, so at most $d$ nodes differ on a level, and they
have $2d$ children to send in the next round; this happens $D$ times.

![Merkle anti-entropy cost vs number of differing keys](images/merkle_exchanges.svg)

**What to look at:** two replicas of 50,000 keys. With depth 14 (16,384 leaves, ~3 keys per
leaf), **1 differing key costs 29 hashes and 8 keys** instead of 50,000 hashes; 100 differing keys
cost 1,479 hashes and 694 keys; 1,000 cost 8,559 hashes and 7,154 keys. With depth 10 (1,024
leaves, ~49 keys per leaf) the hashes are cheaper but every differing leaf ships ~100 keys: 3,000
differences ship **93,926 keys, more than the naive 50,000**. That is because 3,000 random keys hit
almost every leaf: all of them miss a given leaf with probability $(1 - 1/1024)^{3000} = 0.053$, so
about 970 of the 1,024 leaves differ, and each ships its ~96 keys (both copies together). Pick the
depth so a leaf holds a handful of keys, and run repair often enough that $d$ stays small: Merkle trees
win when replicas are *mostly* in sync.

Cassandra's `nodetool repair` builds exactly these trees per token range (the trees have a
bounded size, so for very large ranges each leaf covers many partitions and repair over-streams,
the same effect as the depth-10 curve). The check confirms: `diff` finds exactly the brute-force
set of differing keys in 40 replica pairs, stays within the $1 + 2dD$ bound, and the O(depth)
incremental `update` produces the same root as a rebuild. In the leaderless cluster, after 400
writes with nodes randomly down and no hints, 77 of 150 keys disagree across their home
replicas; one round of pairwise anti-entropy (801 hashes compared, 93 key repairs) brings that
to **0**.

**Deletes need tombstones, and tombstones need repair.** A delete is a write of a tombstone
marker. If a replica missed the delete and the tombstone is garbage-collected before repair runs,
the next repair resurrects the deleted value ("zombie data"). Cassandra's `gc_grace_seconds`
(10 days by default) is the deadline: repair every replica within that window, or deleted data
comes back.

## 9. Time and order: physical clocks, Lamport clocks, vector clocks, HLC

**The problem.** Every conflict question reduces to "which write came first, or were they
concurrent?", and wall clocks cannot answer it. **Skew:** NTP typically holds servers within about
a millisecond on a good LAN and tens of milliseconds over the internet; a broken node can be off
by seconds. **Drift:** quartz gains or loses tens of parts per million (Spanner's TrueTime assumes
at most 200 µs per second). **Jumps:** time-of-day clocks step backwards on NTP corrections and
leap seconds, so measure durations with a monotonic clock (Cloudflare's 2017 outage, section 15).

So systems order events **logically**. Lamport (1978) defined **happens-before** ($a \to b$): same
process in order, or send before its receive, or transitively. If neither $a \to b$ nor
$b \to a$, the events are **concurrent**: neither can "win" on causal grounds.

In the table, $\Rightarrow$ means "if ... then" and $\Leftrightarrow$ means "exactly when". A vector clock
is a list of numbers, and $V(a) < V(b)$ means: every entry of $V(a)$ is ≤ the same entry of $V(b)$, and at
least one is smaller. So [1,0,1] < [2,0,1], but [0,1,0] and [1,0,1] are **incomparable**: neither is
smaller.

| Clock | State | Guarantee | Cannot |
|---|---|---|---|
| **Lamport** | 1 integer: tick; on receive `max(local, msg) + 1` | $a \to b \Rightarrow L(a) < L(b)$ | detect concurrency |
| **Vector clock** | 1 integer per process; merge = pointwise max | $a \to b \Leftrightarrow V(a) < V(b)$; incomparable = concurrent | stay small with many writers |
| **Hybrid logical (HLC)** | (max wall time seen $l$, counter $c$) | $a \to b \Rightarrow HLC(a) < HLC(b)$ and $l - pt \le$ skew | detect concurrency |
| **TrueTime** (Spanner) | interval $[t-\varepsilon, t+\varepsilon]$ from GPS + atomic clocks | non-overlapping intervals are ordered in real time | work without special hardware; commits wait about $2\varepsilon$: the timestamp is the latest edge, and the commit is released when the earliest edge has passed it |

`./run replication/clocks` runs the first three side by side:

```
   # proc  kind wall ms Lamport  vector clock  HLC (l, c)
   0   P2  send    1000       1  [0,0,1]       (1000, 0)
   1   P0  recv     996       2  [1,0,1]       (1000, 1)
   ...
   4   P1  send    1003       1  [0,1,0]       (1003, 0)
```

Event 1 is a receive whose wall clock (996) is *earlier* than its send (1000): ordering by wall
time would put the effect before its cause. HLC says (1000, 1): it adopted the sender's larger
time. Events 4 and 1 are concurrent ([0,1,0] vs [1,0,1] are incomparable) yet Lamport's 1 < 2
suggests an order.

The check builds 150 random message-passing executions, computes happens-before by brute force
(transitive closure of program order and send→receive edges), and finds: vector clocks match the
definition on **all 117,000 event pairs**; for Lamport clocks and HLC, $a \to b$ always gives $a$ the
smaller timestamp; Lamport orders **55,178 of 61,382 concurrent pairs**, meaninglessly. That is why
Dynamo used vector clocks.

### Hybrid logical clocks

Vector clocks grow with the number of writers; Lamport clocks are unrelated to real time, so you
cannot ask for "a snapshot as of 10:00:00". HLC (Kulkarni et al., 2014) fits in 64 bits:

```cpp
// clocks.hpp, HLC::receive(msg, pt): pt is the receiver's own wall clock
const i64 l = std::max({time_.l, msg.l, pt});
i64 c = 0;
if (l == time_.l && l == msg.l) c = std::max(time_.c, msg.c) + 1;
else if (l == time_.l) c = time_.c + 1;
else if (l == msg.l) c = msg.c + 1;
return time_ = {l, c};
```

![HLC drift from physical time](images/hlc_drift.svg)

**What to look at:** left, four processes with clock offsets −19.5, −10.5, −5.2 and +5.0 ms.
The fastest never deviates from its own clock; the slowest is pulled up by up to 24 ms, its gap
to the fastest clock it heard from. Right, the worst l − pt over 20 executions is 0, 5, 9, 18,
36, 73 ms for skews of 0, 5, 10, 20, 40, 80 ms: always within skew + 1 ms (truncation), and the
counter stays small (≤ 39). CockroachDB uses HLC timestamps for MVCC with a configured maximum
clock offset (500 ms by default; a node that exceeds it shuts itself down), and MongoDB's cluster
time for causally consistent sessions is a hybrid logical clock.

**When not to use timestamps:** to detect concurrent writes (use version vectors), or for
real-time order without bounded skew (consensus, or TrueTime plus commit wait:
[`../consensus/`](../consensus/)).

## 10. Concurrent writes, siblings and version vectors

**The problem.** Two clients read the cart, both add an item, both write back. With LWW one item
vanishes. Dynamo's answer: tag every value with a **version vector** (a vector clock per key,
with one entry per replica that coordinated a write), keep every version that is not dominated by
another as a **sibling**, return all siblings on read, and let the client merge them on the next
write. `./run replication/leaderless` does exactly this:

```
Two clients update the cart concurrently from the same context:
  get -> 2 siblings: [['book', 'mug']@{C:2}, ['book', 'pen']@{C:1,D:1}]
  client merges (union) and writes back -> [['book', 'mug', 'pen']@{C:3,D:1}]
```

Both writes started from `{C:1}`. One was coordinated by C (`{C:2}`), the other by D
(`{C:1,D:1}`); neither dominates the other, so both survive. The merged write carries the merge
of both clocks plus one increment, so it dominates both and replaces them everywhere it lands.
The storage rule (`merge_versions`) keeps every version not dominated by another.

**The traps:**

- **Deleted items resurface.** The client merges siblings by set union, so an item removed in one
  sibling but present in the other comes back. The Dynamo paper says so explicitly for the
  shopping cart. The fix is to make the value a CRDT (an OR-Set, section 11) instead of a plain
  set.
- **Whose entry do you increment?** Dynamo increments the coordinating node's entry. If two
  blind writes (no context) are coordinated by the *same* node, the second gets a larger counter
  and silently dominates the first: a lost update. Riak first used per-client entries (which made
  vectors grow with the number of clients) and later adopted **dotted version vectors** to fix
  both problems. `leaderless.hpp` uses per-node entries like Dynamo; exercise 5 asks you to break
  it.
- **Sibling explosion.** A client that keeps writing without first reading creates a new sibling
  each time. Production stores cap siblings and log loudly.

## 11. CRDTs: replicas that converge by construction

**The problem.** Siblings push conflict resolution onto every client. A **conflict-free replicated
data type (CRDT)** puts it in the type: replicas update locally with no coordination, exchange
state in any order, any number of times, and are **guaranteed to converge** once they have seen the
same updates (Shapiro et al., 2011). A state-based CRDT's merge must be a **semilattice join**. That is
only a name for an operation (written $\sqcup$, read "merged with") that obeys three rules. "Take the
larger number" is one: max(3, 5) = max(5, 3), max(max(3, 5), 4) = max(3, max(5, 4)) and max(5, 5) = 5.
In general:

```math
a \sqcup b = b \sqcup a \qquad (a \sqcup b) \sqcup c = a \sqcup (b \sqcup c) \qquad a \sqcup a = a
```

The first rule (commutativity) tolerates reordering, the second (associativity) any grouping (gossip
relays), the third (idempotence) duplicates and retries. The G-Counter: one slot per replica, each
increments only its own, merge is the pointwise max:

```cpp
// crdt.hpp, GCounter
GCounter merge(const GCounter& other) const {
    GCounter out = *this;
    for (const auto& [replica, n] : other.counts) out.counts[replica] = std::max(out.counts[replica], n);
    return out;
}
```

| CRDT | Merge | Caveat |
|---|---|---|
| **G-Counter** / **PN-Counter** | pointwise max (of P and N) | O(replicas) state; cannot enforce "≥ 0" |
| **LWW-Register** | larger (timestamp, replica) | loses concurrent writes (section 5) |
| **MV-Register** | union minus dominated | client resolves siblings |
| **OR-Set** (add-wins) | union of add-tags and removed tags | tombstones grow (compacted with version vectors in production) |
| **RGA** (sequence) | op-based (section 12) | tombstones per deleted character |

The OR-Set fixes Dynamo's resurrected items: `remove(e)` tombstones only the add-tags of `e` it has
**observed**, so a concurrent add survives (`merged: ['eggs', 'milk'] (add wins)` in the demo).

**What the check shows.** For each of the five state-based types, 1,200 random triples of
reachable states satisfy all three laws, and **200/200** runs with random, stale, duplicated,
reordered delivery converge (counters to the exact count). The negative control is a merge that
*adds* the other replica's counts: commutative and associative but not idempotent, it is wrong in
**184 of 200 runs, by up to 11.8×**, the classic bug of a non-idempotent merge behind an
at-least-once transport. **Op-based** CRDTs ship operations instead (smaller), but need
exactly-once (or deduplicated) causal delivery; RGA below is one.

![Gossip rounds to converge vs fanout](images/crdt_gossip.svg)

**What to look at:** every replica starts with one update (a grow-only set, merge = union) and
pushes its state to `fanout` random peers per round. With 1,000 replicas: 20.4 rounds at fanout
1, 12.4 at 2, 7.6 at 4, 5.0 at 8. Ten times more replicas (100 → 1,000) costs only ~7 more rounds
at fanout 1 (13.2 → 20.4): logarithmic. Follow one update to see why. At first the group that knows it
doubles each round. You must double 1 about $\log_2 n$ times to reach $n$ (10 times for 1,000, because
$2^{10} = 1024$), so that takes $\log_2 n$ rounds. Then the last few replicas must be found by chance,
which takes about $\ln n$ more rounds ($\ln$ counts factors of $e$ instead of 2). Together that is
6.6 + 4.6 ≈ 11 rounds for $n$ = 100 and 10 + 6.9 ≈ 17 for 1,000; waiting for the slowest of all $n$
updates costs a few more. Losing 30% of messages costs ~50% more rounds at fanout 1 and ~40% at fanout
8, never correctness. Cassandra membership, Serf/Consul (SWIM) and Riak's ring state spread this way.

**When not to use a CRDT:** for **invariants across replicas** ("balance ≥ 0", "username unique",
"≤ 100 seats"): two replicas can each accept locally and the merge violates the invariant; such
operations are not *invariant-confluent* (Bailis et al.) and need coordination. When
**metadata growth** (tombstones, per-replica entries) is unacceptable. And when the merged result
must make sense to a human: CRDTs guarantee convergence, not intention.

## 12. Collaborative text: RGA vs operational transformation

**The problem.** Index-based edits do not commute: "insert at 3" means something else after a
concurrent "delete at 1". Applying random pairs of edits in both orders without transformation,
**1,990 of 3,000** pairs end with different documents.

**RGA** (Roh et al., 2011) gives every character a unique id `(lamport counter, replica)`; an
insert names the character it goes *after*, and concurrent inserts after the same character are
ordered by descending id:

```cpp
// crdt.hpp, RGA::_integrate()
i64 i = *index_of(op.after) + 1;
// Skip concurrent inserts with larger ids, and everything that was typed after them.
while (i < static_cast<i64>(elements_.size()) && elements_[i].id > op.id) ++i;
elements_.insert(elements_.begin() + i, {op.id, op.ch, false});
```

Deletes leave tombstones (a concurrent insert may refer to the deleted character); ops are
deduplicated by id and wait in `pending` until their reference arrives. The demo: three replicas
edit "cat" into `'!cat'`, `'cats'` and `'bat'`; after delivery in random order with duplicates all
three read `'b!ats'`. The check: **300/300** runs of 3 replicas × 30 concurrent edits converge, and
with one writer RGA equals plain string editing on **200/200** scripts. The skip rule works because
anything inserted after a larger-id sibling has an even larger Lamport counter, so the sibling's
whole subtree is skipped as a block.

**OT** (Google Docs, after Jupiter, Nichols et al. 1995) keeps index-based ops and transforms each
incoming op against concurrent ones. **TP1** (two sites converge) holds on **3,000/3,000** pairs.
With three concurrent ops and no agreed order, transformation paths must also agree (**TP2**); the
simple transform breaks it on **47 of 3,000** triples. Correct TP2 transforms proved notoriously
hard, so practical OT uses a **central server** that orders operations, needing only TP1.

| | OT (Google Docs) | Sequence CRDT (RGA, Yjs, Automerge) |
|---|---|---|
| Topology | central server orders ops | peer-to-peer or any relay; offline |
| Metadata | small | id per character + tombstones (Yjs compacts runs) |
| Offline for days | hard | natural |
| Known anomalies | needs the server for correctness | some sequence CRDTs (Logoot, LSEQ) interleave concurrently typed words (Kleppmann et al., 2019); RGA keeps a user's forward-typed run together |

**When not to use either:** structured documents with a server and rare same-field conflicts:
server-ordered LWW per property is simpler. That is Figma's choice (section 15).

## 13. The consistency ladder

Every mechanism in this folder buys a rung on this ladder; [`../consensus/`](../consensus/) buys
the top ones.

```mermaid
flowchart TD
    E["Eventual consistency<br/>replicas converge if writes stop"] --> S["Session guarantees<br/>read-your-writes, monotonic reads"]
    S --> CP["Consistent prefix<br/>no answer before its question"]
    CP --> CA["Causal consistency<br/>everyone sees causes before effects"]
    CA --> SQ["Sequential consistency<br/>one global order, per-process order kept"]
    SQ --> LIN["Linearizability<br/>one global order that respects real time"]
    LIN --> SS["Strict serializability<br/>linearizable multi-key transactions"]
```

| Model | Guarantee | Available during a partition? | Cost | Mechanism here or elsewhere |
|---|---|---|---|---|
| Eventual | converge when writes stop | yes | none | async replication, LWW, anti-entropy |
| Session guarantees | per-client sanity | yes (with sticky routing) | tokens, routing | LSN token, sticky replica (section 4) |
| Causal | causes before effects, for everyone | yes (strongest model that is) | dependency metadata | vector clocks, version vectors (sections 9–10) |
| Linearizable | behaves like one copy, in real time | no (minority side must refuse) | a round trip to a majority per op | Raft/Paxos, [`../consensus/`](../consensus/) |
| Strict serializable | linearizable transactions | no | consensus + concurrency control (+ commit wait with TrueTime) | Spanner, CockroachDB ([`../databases/`](../databases/), [`../consensus/`](../consensus/)) |

The principal-level habit: **name the rung each operation needs, not each system**. A social app
needs read-your-writes on the profile edit, causal order in comment threads, eventual for like
counts, and linearizability only for "username taken?". Buying linearizability for all of it
costs a cross-region round trip on every write; buying eventual for all of it gets you the
"comment disappeared" bug report.

## 14. Failure detection and membership: phi accrual and SWIM

**The problem.** Section 3's failover starts with "detect that the leader died"; section 8's
sloppy quorum needs "the next *healthy* node"; a Raft follower must decide when to stand for
election; a gossip ring must know who to gossip with. All of them ask one question, and from the
outside a crashed node, a node frozen in a 2-second GC pause and a lossy link look identical:
silence. Chandra and Toueg (JACM 1996) define the two properties a detector would like:
**completeness** (every crashed process is eventually suspected) and **accuracy** (live processes
are not). In an asynchronous network you cannot have both perfectly, so practical detectors keep
strong completeness and trade accuracy against **detection time** and **network load**, the four
properties the SWIM paper uses to compare designs.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Fixed timeout** | suspect after $T$ ms of silence | trivial | one $T$ for every link; GC pauses become false positives | few nodes, one homogeneous network |
| **Phi accrual** | per-link inter-arrival statistics turn silence into a suspicion level | self-tunes per link; each app picks a threshold | its distribution assumption fails on heavy tails | point-to-point monitoring: Cassandra, Akka |
| **All-to-all heartbeats** | everyone tells everyone, every period | simple, fast | $O(n^2)$ messages | small groups |
| **SWIM** | random probes, indirect probes, suspicion, piggybacked updates | $O(1)$ load and detection time per member, $O(\log n)$ spread | weakly consistent views; removal waits for suspicion | large groups: Consul, Serf, Nomad, Ringpop |
| **Consensus leases** | alive while it renews a lease in Raft/ZooKeeper | one agreed answer, fencing | a dependency on the lease service | one owner needed ([`../consensus/`](../consensus/)) |

### Phi accrual: an adaptive timeout with a meaning

Hayashibara, Défago, Yared and Katayama (SRDS 2004) separate *monitoring* from *interpretation*.
The monitor does not answer yes or no. It reports a **suspicion level** $\varphi$ (phi) that grows while
a node stays silent, and that has a meaning:

| Chance that a live node is silent for even longer than this | $\varphi$ |
|---|---|
| 10%, or 1 in 10 | 1 |
| 1%, or 1 in 100 | 2 |
| 0.000001%, or 1 in 100,000,000 | 8 |

So $\varphi$ counts the zeros: it is $-\log_{10}$ of the chance. To get the chance, the monitor keeps the
last `window` heartbeat inter-arrival times (1,000 in the paper's experiments, and in Cassandra) and
fits a **normal distribution** (the bell curve) with their mean $\mu$ and standard deviation $\sigma$, the
typical distance from the mean. Let $F_{\mu,\sigma}(t)$ be the probability that such a random time is at
most $t$, and $T_{\text{last}}$ the arrival time of the last heartbeat:

```math
\varphi(t_{\text{now}}) = -\log_{10} P_{\text{later}}(t_{\text{now}} - T_{\text{last}}),
\qquad P_{\text{later}}(t) = 1 - F_{\mu,\sigma}(t)
```

"Suspect when $\varphi \ge 8$" means "the chance that a heartbeat still arrives later than this is
$10^{-8}$", *if* inter-arrival times really are normal. Because $\varphi$ only grows between
heartbeats, a threshold on $\varphi$ is an adaptive timeout $\mu + z\sigma$ that each link learns
for itself. Here $z$ is the number of standard deviations above the mean that belongs to the threshold:
a normal variable is more than 5.61 of them above its mean with probability $10^{-8}$, so $z = 5.61$ for
$\varphi = 8$. The quiet link in the figure below has $\mu$ = 1,000 ms and $\sigma$ = 4.0 ms, so its
timeout is 1,000 + 5.61 × 4.0 ≈ 1,022 ms (1,023 averaged over the run, because both are learned anew
at every heartbeat).

```cpp
// membership.hpp, PhiAccrual
double phi(double t_now) const {
    const auto [mu, sigma] = fit();
    const double z = (t_now - *last_ - mu) / std::max(sigma, 1e-9);
    return phi_of(normal_sf(z));  // -log10 of P(Z > z), Z standard normal
}
```

The check verifies $\varphi$ against a brute-force numerical integral of the normal density (max
error $8 \times 10^{-9}$), and that the promise holds when the model holds: with normally
distributed inter-arrivals, thresholds 1, 2 and 3 are wrong on **10.05%, 1.05% and 0.108%** of
99,000 heartbeat gaps (promised: 10%, 1%, 0.1%).

![Phi accrual vs fixed timeouts](images/failure_detectors.svg)

**What to look at:** left, $\varphi$ against silence on two links with 1 s heartbeats: a quiet
one (5 ms jitter) and a busy JVM (one heartbeat in five delayed by an Exp(150 ms) stop-the-world
pause, rare 1.5 s pauses, 0.1% loss). Threshold 8 becomes a **1,023 ms** timeout on the quiet
link and **1,637 ms** on the busy one. A fixed 1,100 ms timeout, generous on the quiet link,
suspects the busy JVM **361 times an hour** (phi 8: 17.9). Right, a fleet of 80% quiet and 20%
busy links with every setting swept: at the same ~3.6 false suspicions per link per hour, phi 8
detects a crash in **1,143 ms** on average and the best single fixed timeout in **1,600 ms**:
phi spends patience only where a link needs it. Orange adds Akka's guards (a 100 ms floor on
$\sigma$, a 1 s pause added to $\mu$): 0.2–0.5 false suspicions per hour at 2.1–2.6 s.

Two lessons, both measured by `detector_run`:

- **On one stationary link, phi is just a well-placed timeout.** The busy link at phi 8
  (1,602 ms, 17.9/h) and a fixed 1,600 ms timeout (17.7/h) are the same point. Phi's value is that
  one setting fits every link and keeps fitting as a link drifts (a 1,000-heartbeat window at 1 s
  re-learns in ~17 minutes), plus a graded level different consumers can act on: the paper's
  master stops sending a worker new jobs at a low $\varphi$, cancels its jobs at a moderate one
  and removes it at a high one.
- **The normal model lies about heavy tails.** GC pauses are not normal: on the busy link phi 8
  is wrong on **0.51%** of gaps, not $10^{-8}$. The paper's one-week Japan–Switzerland trace
  (100 ms heartbeats, bursty loss) shows the same mismatch: the mistake rate fell in two steps,
  once the threshold reached ~2 (late heartbeats) and again around 8–12, where single lost
  heartbeats stopped triggering suspicions. Production versions
  patch the model. Akka adds `acceptable-heartbeat-pause` and `min-std-deviation` (default
  threshold 8; its docs suggest 12 on EC2). Cassandra assumes *exponential* inter-arrivals: with the
  measured mean $\bar{x}$, a gap is longer than $\Delta t$ with probability $e^{-\Delta t / \bar{x}}$, and
  because $-\log_{10} e^{-y} = y / \ln 10$ this gives $\varphi = \Delta t / (\bar{x} \ln 10)$. Its default
  `phi_convict_threshold` of 8 therefore convicts after $8 \ln 10 \approx 18.4$ mean intervals of
  silence.

### SWIM: probe a few, ask others, suspect, gossip

All-to-all heartbeating costs every member $n - 1$ messages per period: 1,000 nodes with 1 s
heartbeats send a million messages per second, and gossiping heartbeat tables (van Renesse et
al., 1998) shrinks the message count but grows each message with $n$. **SWIM** (Das, Gupta and
Motivala, DSN 2002) separates the two jobs. **Failure detection:** every protocol period $T'$
each member pings one target; if no ack arrives within a timeout set from the round-trip time
(the paper requires $T'$ to be at least three round trips), it asks
$k$ random members to `ping-req` the target on its behalf, which routes around a bad link between
the two. **Dissemination:** membership updates ride on the pings and acks the detector sends
anyway (infection-style), so there are no extra packets.

```mermaid
sequenceDiagram
    participant I as Mi (prober)
    participant H as Mk (one of k helpers)
    participant J as Mj (target)
    I->>J: ping, carrying up to 6 membership updates
    Note over I: no ack within the timeout
    I->>H: ping-req for Mj
    H->>J: ping
    J-->>H: ack
    H-->>I: ack, forwarded
    Note over I: any ack before the period ends means Mj is alive
    Note over I: none at all means mark Mj Suspect and gossip it
```

`./run replication/membership` prints exactly this period with the direct ping dropped: three
`ping-req`s leave when the 50 ms timeout fires, the helpers ping the target, and three forwarded
acks arrive by 55.9 ms, so nobody is suspected.

**The suspicion subprotocol.** Basic SWIM declares a member dead the first time a period ends
without an ack, so a member that loses a few packets, or pauses, is thrown out. Instead, the
prober marks it **Suspect** and gossips that; every member that learns it starts its own
suspicion timer; if the timer expires first, it declares **Confirm** (dead) and gossips that. A
suspected member that hears the rumour refutes it by incrementing its own **incarnation number**
and gossiping **Alive**. The paper's preference rules decide which message wins:

```cpp
// membership.hpp, overrides(fresh, known): both are a status and an incarnation number
if (known.status == Status::Dead) return false;  // nothing overrides Confirm
if (fresh.status == Status::Dead) return true;   // Confirm overrides everything else
if (fresh.status == Status::Suspect && known.status == Status::Alive) return fresh.incarnation >= known.incarnation;
return fresh.incarnation > known.incarnation;  // Alive over anything, or Suspect over Suspect
```

```mermaid
stateDiagram-v2
    [*] --> Alive
    Alive --> Suspect: a period ends with no ack, direct or indirect
    Suspect --> Alive: the member refutes with a higher incarnation
    Suspect --> Confirmed: the suspicion timer expires first
    Confirmed --> [*]
```

These rules are a total order: incarnation first, Suspect above Alive at equal incarnation, Confirm
on top. (The check compares all 96 pairs of updates with incarnations 0 to 3.) The largest update wins
whatever the order of arrival, so **0 of 300** random sets of updates end differently over 6 delivery
orders, while "last message wins" disagrees on 275 of 300. Only the member itself raises
its incarnation, so a stale rumour never beats its refutation. (The paper also lets a member that
pings a suspect successfully gossip Alive; under these rules that cannot beat a Suspect of the
same incarnation, so here, as in memberlist, only the suspect's own refutation clears it.)

**The numbers, from `membership.cpp`, the figure and the check:**

| Property | Paper's analysis | Measured here |
|---|---|---|
| First detection of a crash | $1 / (1 - (1 - \frac{1}{n-1})^{n-1}) \to e/(e-1) \approx 1.58$ periods, almost independent of $n$ | 1.61 periods at $n = 16$ over 300 crashes (formula 1.55); 1.53–1.61 for $n$ = 8 to 256 in the figure (300 crashes per size) |
| P(probe of a live member fails), when each message arrives with probability $q$ | $(1 - q^2)(1 - q^4)^k$ | 10% loss, $k = 3$: 0.68% (65 of 9,600) vs 0.77%; $k = 1$: 6.5%; $k = 0$: 19% |
| Spread of an update to everyone | after $\lambda \ln n$ periods all but $n^{2 - 2\lambda}$ members have it | 2.15 periods at $n = 16$, 4.37 at 128, 5.09 at 256 (figure, 300 crashes per size): +0.68 to +0.96 per doubling, vs $\ln 2 = 0.69$ for $\ln n$, so it grows like $\ln n$ |
| Messages per member per period | constant (one ping, one ack, on average) | 2.00 at every $n$ from 8 to 256 (all-to-all: $n - 1$) |
| Worst gap between probes of one target | round-robin over a shuffled list of the $m = n - 1$ other members: a target probed first in one traversal and last in the next waits $(m - 1) + m$, so $\le 2m - 1 = 2n - 3$ periods | 61 at $n = 32$ (31 targets, bound 61); uniformly random targets: 209 |

**Where the first three formulas come from.**

- *First detection.* In one period each of the other $m = n - 1$ members picks the crashed one with
  probability $1/m$, so all of them miss it with probability $(1 - 1/m)^m$. That is 0.349 for $m$ = 10 and
  0.366 for $m$ = 100; it approaches $1/e$ = 0.368. So somebody finds the crash with probability
  $p \approx 1 - 1/e = 0.632$ in each period, and an event with chance $p$ per try takes $1/p$ tries on
  average (a six takes 6 throws of a die): $1/0.632 = 1.58$ periods.
- *False suspicion.* A direct probe needs 2 messages (ping, ack), so it fails with probability $1 - q^2$.
  The detour over one helper needs 4 (ping-req, ping, ack, forwarded ack) and fails with probability
  $1 - q^4$. A live member is suspected only if the direct probe and all $k$ detours fail: multiply.
- *Spread.* Here $\lambda$ is a multiplier that you choose, not the write rate of section 2. In the paper's
  epidemic model, the number of members without the update shrinks like $n^2 e^{-2t}$ after the first few
  periods. Put in $t = \lambda \ln n$ periods, and $n^2 \cdot n^{-2\lambda} = n^{2 - 2\lambda}$ are left: for
  $\lambda = 2$ and $n = 128$, 0.00006 of a member, so almost surely nobody.

![SWIM: detection, load, false suspicions, false removals](images/swim.svg)

**What to look at:** top left, averaged over 300 crashes per size, the first detection stays at
1.53–1.61 periods next to the dashed closed form at every size, while the suspicion's spread to
*every* member grows like $\ln n$: 1.18 periods at 8 members, 5.09 at 256, gaining 0.68–0.96 per
doubling (the dashed $\ln n$ gains 0.69) and staying 0.45–0.9 periods below it. Top right, 2.00
messages per member per period at every size vs 255 for all-to-all heartbeats at 256 members.
Bottom left, simulation dots on the closed form: each helper multiplies false suspicions by
$1 - q^4 \approx 0.34$ at 10% loss.
Bottom right, 32 healthy members, 10% loss, no crash ever: basic SWIM throws out **22** in 150
periods; suspicion with $k = 3$ keeps all 32; with $k = 1$, 9 suspicions still time out before
their refutations arrive. The paper's 10%-loss experiment has the same shape: of 17 members, 12
survived with suspicion, 4 and 2 without.

**A paused member, end to end** (`membership.cpp`): member 5 of 8 stops the world for 1.5 s;
seven members suspect it; at 4.5 s it hears the rumour, bumps its incarnation to 1 and gossips
Alive; by 7.4 s everyone has the refutation, inside the 9 s suspicion timeout
($3 \lceil \ln 9 \rceil$ periods).

**Production knobs.** The paper's prototype used $k = 1$, $T' = 2$ s, at most 6 updates per
message and $3\lceil\log(N+1)\rceil$ both as the piggyback count and as the suspicion timeout in
periods (`Swim` uses $\lambda \lceil \ln(n+1) \rceil$ the same way). HashiCorp's memberlist
(Consul, Serf, Nomad) defaults to a 1 s probe interval, 500 ms probe timeout and 3 indirect
checks; its code (`util.go`) uses **base-10** logarithms: suspicion timeout
$= 4 \cdot \max(1, \log_{10} n) \cdot$ probe interval, and retransmit limit
$= 4 \cdot \lceil \log_{10}(n+1) \rceil$ (at $n = 1{,}000$: 12 s and 16 retransmits), plus
Lifeguard (section 15), which lets the suspicion timeout start up to 6× longer and shrink as
confirmations arrive. Every knob is the same trade: a longer suspicion timeout means fewer false
removals and slower removal of real crashes (at $n = 32$ a crash is removed everywhere after ~16
periods, 12 of them the timeout).

**When not to use gossip membership:** as the source of truth for anything that must have one
owner. Views are weakly consistent (two members can disagree for several periods) and a
partitioned group happily runs as two groups. Use it to route requests and pick gossip peers;
use consensus leases with fencing for leadership and locks. And watch for **gray failure**
(Huang et al., HotOS 2017): a node that answers pings while failing real requests looks healthy
to every detector here, so feed request-level errors and latency into health decisions too.

## 15. Case studies

### Amazon Dynamo: the always-writeable shopping cart

**Context:** Amazon's internal key-value store behind the shopping cart, with SLAs stated at the
99.9th percentile.

**Problem:** A failed "add to cart" loses revenue: writes had to succeed during node failures and
partitions, even if copies diverged.

**What they did:** Sections 6–10: consistent hashing with virtual nodes, per-service (N, R, W)
(typically (3, 2, 2)), sloppy quorums + hinted handoff, vector clocks with client-merged
siblings, read repair, Merkle anti-entropy, gossip membership. Toy: `leaderless.hpp`, `merkle.hpp`.

**Trade-off / what it cost:** Clients merge siblings, and union merges can resurrect deleted items
(the paper says so); in a 24-hour profile over 99.9% of requests saw a single version.

**Lesson for your interviews:** "Dynamo chose write availability and pushed conflicts to the
application: right for a cart, wrong for a balance." (The later DynamoDB *service* elects a
leader per partition with Multi-Paxos, ATC 2022.)

**Source:** DeCandia et al., *Dynamo: Amazon's Highly Available Key-value Store*, SOSP 2007.

### Apache Cassandra: LWW cells, tunable consistency, repair as a chore

**Context:** Dynamo-style replication with a Bigtable-style data model, open-sourced by Facebook.

**Problem:** Facebook's inbox search needed very high write throughput across data centers with
no single point of failure.

**What they did:** LWW per cell with microsecond timestamps (section 5); per-request consistency
levels ONE/QUORUM/LOCAL_QUORUM/ALL (sections 6–7); hints kept for 3 hours by default; read repair
and Merkle `nodetool repair` (section 8); tombstones with `gc_grace_seconds` (10 days default);
Paxos-based lightweight transactions for compare-and-set.

**Trade-off / what it cost:** Concurrent writes to a cell silently lose one; deletes resurrect if
repair misses the grace window.

**Lesson for your interviews:** "With LWW, design cells to be written once (unique keys, append),
and run repair as a scheduled, monitored job."

**Source:** Lakshman and Malik, *Cassandra: A Decentralized Structured Storage System*, ACM SIGOPS
OSR 2010; Apache Cassandra documentation.

### GitHub, October 21, 2018: a 43-second partition, a day of degradation (outage)

**Context:** MySQL primaries in a US East Coast data center, replicas on the West Coast,
automated failover by Orchestrator.

**Problem:** Network maintenance cut the East Coast data center off for 43 seconds; Orchestrator
promoted West Coast primaries. Writes accepted in the East had not replicated west, and the West
then accepted new writes: two divergent histories.

**What they did:** Chose integrity over availability: paused webhooks and Pages builds, restored
from backups, replicated forward, reconciled the divergent writes. GitHub reports 24 hours and
11 minutes of degraded service, and committed to stop promoting primaries across regions.

**Trade-off / what it cost:** A day of degradation instead of silently discarding user writes.

**Lesson for your interviews:** "Async cross-region failover during a partition creates two
histories; lost writes ≈ write rate × unreplicated window (section 3), and reconciling is manual."

**Source:** GitHub Blog, *October 21 post-incident analysis*, 2018.

**Full analysis:** [`case_studies/postmortems.md`, incident 8](../case_studies/postmortems.md#8-github-43-seconds-of-partition-24-hours-of-degradation-2018-10-21): timeline, contributing factors and every fix.

### Amazon Aurora: quorums under a relational database

**Context:** AWS's MySQL/PostgreSQL-compatible cloud database.

**Problem:** Survive losing an availability zone plus one more node without losing data.

**What they did:** The database ships only redo log records to storage that keeps **6 copies in
3 AZs**; writes need **4/6**, read quorums **3/6** (3 + 4 > 6, and 4 + 4 > 6 so writes overlap);
10 GB segments make re-replication fast. Normal reads skip quorums because the single writer
knows which copies are current.

**Trade-off / what it cost:** One writer per database; 6 copies of storage.

**Lesson for your interviews:** "Choose N, R, W from the failure you must survive (AZ + 1), then
make repair fast: quorum math works under a single-leader database too."

**Source:** Verbitski et al., *Amazon Aurora: Design Considerations for High Throughput
Cloud-Native Relational Databases*, SIGMOD 2017.

### Figma: multiplayer without OT

**Context:** Browser-based design tool where many people edit one document at once.

**Problem:** Real-time co-editing of a tree of objects, simple enough to get right.

**What they did:** Rejected OT as too complex; borrowed CRDT ideas but kept a **central server
as the authority**. Each object property behaves like a last-writer-wins register ordered by the
server; clients apply edits optimistically and ignore server updates to properties with
unacknowledged local edits; children are ordered with fractional indexes.

**Trade-off / what it cost:** Needs the server; concurrent edits to one property keep one value,
fine for design properties, not for text.

**Lesson for your interviews:** "Pick the weakest merge rule your data tolerates; with a server
anyway, per-property LWW beats a full CRDT."

**Source:** Evan Wallace, *How Figma's multiplayer technology works*, Figma blog, 2019.

### Google Docs: OT through a central server

**Context:** Real-time collaborative text editing.

**Problem:** Concurrent index-based edits do not commute (section 12).

**What they did:** Every change is an operation; the server keeps the revision log, transforms
incoming operations against concurrent ones and broadcasts them: Jupiter's client-server design,
which only needs TP1.

**Trade-off / what it cost:** A server per document; long offline sessions are hard.

**Lesson for your interviews:** "OT works at scale when a server orders operations; CRDTs win for
peer-to-peer and offline. Both converge; neither guarantees the merged sentence makes sense."

**Source:** Google Drive Blog, *What's different about the new Google Docs*, 2010; Nichols et al.,
Jupiter, UIST 1995.

### Riak: CRDTs and dotted version vectors in production

**Context:** Basho's Dynamo-inspired key-value store.

**Problem:** Sibling explosion and hand-written merges (section 10).

**What they did:** Riak 2.0 (2014) shipped CRDT-based **data types** (counters, sets, maps,
registers, flags) and **dotted version vectors**. Riot Games described moving League of Legends
chat persistence from sharded MySQL to Riak, with `allow_mult = true` so concurrent updates to a
player's friends list are kept as siblings and merged by the chat servers (section 10).

**Trade-off / what it cost:** Metadata and tombstone growth; only types that have a merge.

**Lesson for your interviews:** "If concurrent writes are normal, store a type that merges instead
of a register that conflicts."

**Source:** Basho Riak 2.0 documentation (Data Types, Dotted Version Vectors), 2014; Riot Games,
*Chat Service Architecture: Persistence*, Riot Games engineering blog, 2015–2016; Shapiro et
al., *Conflict-free Replicated Data Types*, SSS 2011.

### Cloudflare, January 1, 2017: time went backwards (outage)

**Context:** Cloudflare's DNS service, RRDNS, written in Go.

**Problem:** Across the leap second, a duration computed from two wall-clock readings was
negative; passed to a random-number function that requires a positive argument, it panicked and
some DNS resolutions failed.

**What they did:** Fixed the code and explained why durations need monotonic clocks; Go added
monotonic readings to `time.Time` in Go 1.9 later that year.

**Trade-off / what it cost:** None worth keeping.

**Lesson for your interviews:** "Durations use a monotonic clock; ordering uses logical clocks
(section 9); wall clocks are for humans."

**Source:** John Graham-Cumming, *How and why the leap second affected Cloudflare DNS*,
Cloudflare blog, 2017.

**Full analysis:** [`case_studies/postmortems.md`, incident 5](../case_studies/postmortems.md#5-cloudflare-a-negative-duration-panicked-rrdns-2017-01-01): timeline, contributing factors and every fix.

### HashiCorp memberlist and Lifeguard: when the detector is the sick node

**Context:** memberlist is HashiCorp's Go implementation of SWIM (section 14), the membership and
failure-detection layer under Serf, Consul and Nomad, run on clusters of thousands of machines.

**Problem:** SWIM assumes the prober is healthy. A member starved of CPU, paused, or with a
saturated network misses acks and processes messages late, so it suspects healthy peers and
fails to refute suspicions of itself in time: false positives that start at the *observer*.

**What they did:** Lifeguard extends SWIM with *local health awareness*: a member that notices its
own probes failing raises its timeouts and probes less often (memberlist's awareness multiplier
backs the 1 s probe interval off up to 8×); suspicion timeouts start long and shrink only as
independent members confirm the suspicion; and suspected members are told directly so they can
refute sooner. Toy: `Swim` in `membership.hpp`; exercise 10 adds the shrinking suspicion timeout.

**Trade-off / what it cost:** The paper reports false positives cut by more than 50× on average
(10–100× across tests), with roughly 12% more messages and 6–9% higher 99th and 99.9th percentile
detection and dissemination latency.

**Lesson for your interviews:** "A failure detector measures the path *and* the observer. Before
you trust a verdict, ask whether the node that made it is healthy."

**Source:** Dadgar, Phillips and Currey, *Lifeguard: Local Health Awareness for More Accurate
Failure Detection*, arXiv 1707.00788, 2017; HashiCorp memberlist source (`config.go`).

## 16. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing a replication scheme | picks a database and its default replication | maps each operation to the consistency rung it needs (section 13) | states which failure each choice survives, what it loses (writes or availability), and who decided that trade-off |
| Failover | "the replica takes over" | semi-sync/quorum commit, fencing, tested runbooks | quantifies lost writes as λ × window, decides human vs automatic per blast radius, rehearses it (game days) |
| Conflicts | LWW by default | version vectors or CRDTs where conflicts are real | designs the data model so conflicts cannot occur (single writer per key, append-only, unique ids) |
| Cost | 3 replicas | read replicas sized to read QPS, cross-AZ traffic budgeted | prices cross-region replication bandwidth and storage per year and kills replicas nobody reads |
| Operability | dashboards for lag | alerts on lag growth rate, repair completion, hint backlog | owns the SLO of staleness ("99% of reads within 1 s of the write") and measures it in production |
| Failure detection | "heartbeat with a timeout" | phi or SWIM tuned per environment, false-suspicion rate measured | reacts cheaply and fast to suspicion (route around) but slowly and fenced to confirmation (move ownership); budgets false removals per hour |

- **Durability is a promise with a number.** "Acked = on 2 machines in 2 AZs" is a design
  decision; "acked = in one process's memory" is a future incident. Put it in the API contract.
- **Cross-region replication costs money every second.** Inter-region transfer is billed per
  GB. A 50 MB/s replication stream sends 50 MB × 86,400 s × 30 days = 129,600,000 MB = 129,600 GB per
  month; at an assumed \$0.02/GB that is ≈ \$2,600/month per destination region, before storage.
  Multiply by regions and replicas before saying "active-active everywhere".
- **Decisions age.** LWW on a counter in year 1 is "the balance is wrong" in year 3: loss scales
  with skew/gap and the gap shrinks as traffic grows (section 5). Revisit at every 10× of writes.
- **Migration paths.** Moving from async to semi-sync, or from single-region to multi-region, is a
  dual-write + backfill + verify + cutover project ([`../architecture/`](../architecture/)). Plan
  the verification (checksums, Merkle comparisons) before the cutover, not after.
- **Ownership.** Repair, failover and clock sync belong to the platform; merge functions to the
  product. Incidents happen in the gap.
- **Detection speed is a dial, not a goal.** Every failure detector sits on one curve of
  detection time against false positives (section 14). Pick the point per consumer: a retry
  router can act on a 1 s suspicion; a rebalance that moves terabytes should wait for a confirmed,
  fenced verdict. One global "node down" flag forces the worst of both.
- **The question behind the question.** "How would you replicate this?" usually means "do you
  know what you lose during a partition, and did you choose it on purpose?"

## 17. Practical tips, debugging and common interview mistakes

- **"Users see stale data after an update."** Check whether reads go to replicas; measure lag at
  the time of the complaint; add read-your-writes (LSN token or leader-after-write window).
- **Lag grows linearly and never recovers:** apply throughput < write rate ($\rho > 1$,
  section 2): single-threaded apply, a long transaction or backup on the replica, a bulk job on
  the leader. Throttle the job or parallelize apply.
- **After failover, some orders are "missing":** async replication lost the unreplicated window.
  Recover from the old leader's binlog if the disk survived; then move to semi-sync/quorum commit.
- **Duplicate primary keys after failover:** the new leader's auto-increment was behind; use
  globally unique IDs ([`../partitioning/`](../partitioning/) Snowflake/UUIDv7).
- **Deleted rows come back (Cassandra):** a replica missed the tombstone and repair did not run
  within `gc_grace_seconds`.
- **Values flip between two states:** two writers with LWW and skewed clocks; check NTP offsets.
- **Nodes flap DOWN/UP during GC storms or deploys:** the detector is too eager for the tail of
  heartbeat gaps. Plot inter-arrival times (are they heavy-tailed?), raise the phi threshold or
  acceptable pause, lengthen SWIM's suspicion timeout, and check whether the *observers* were
  CPU-starved at the time (section 14, Lifeguard).
- **Mistakes that cost points in interviews:** saying "eventually consistent" without a bound;
  claiming R + W > N is linearizable; ignoring failover data loss with async replication; using
  wall-clock timestamps to order events; proposing multi-leader without a conflict strategy;
  proposing CRDTs for a constraint like "no overselling"; forgetting that read replicas add lag
  anomalies.

## 18. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Why replicate? Give the reasons and the cost of each.
   <details><summary>Answer</summary>

   Durability (costs storage, and write latency if acks wait for copies), availability (costs
   failover complexity), latency near users (costs staleness or cross-region write latency), read
   throughput (costs lag anomalies). $1-(1-a)^n$ assumes independent failures; correlated ones
   (same rack, same bug) are the real limit.

   **Follow-up:** All three replicas sit in one availability zone and the zone loses power. Now
   what? — The independence behind $1-(1-a)^n$ is gone: availability is now that of the zone,
   however many copies you keep. Spread replicas over failure domains (racks, zones; regions for
   disasters) and size for the failure you must survive, as Aurora does with 6 copies in 3 zones
   (zone + 1).

   </details>

2. [Senior] Sync vs async vs semi-sync replication: which loses data on failover?
   <details><summary>Answer</summary>

   Async acks after the leader's log: fastest, loses the unreplicated window. Semi-sync acks after
   one follower received it: no loss if you promote that follower; + one RTT (p99 6.4 ms here).
   Sync-all waits for the slowest (p99 9.5 ms) and blocks if one is down. MySQL semi-sync falls
   back to async after a timeout: 803 writes lost in a 1 s stall with a 200 ms timeout.

   **Follow-up:** Semi-sync acked from follower B, then the leader and B die together. Is the
   write safe? — No: semi-sync guarantees a second copy, not that the copy survives a correlated
   failure; if the lagging follower is promoted the write is gone. Put the semi-sync follower in
   another zone, or wait for a quorum (PostgreSQL `ANY 2 (...)`), and promote only a follower
   that has the write.

   </details>

3. [Staff] Why does replication lag sometimes grow without bound?
   <details><summary>Answer</summary>

   A follower is a queue with utilization $\rho$ = write rate × apply cost. Single-threaded apply
   with $\rho > 1$ (bulk load, long transaction) grows lag linearly, by $\rho - 1$ seconds per second:
   the slow follower went from p99 10.8 ms at 1.0 writes/ms to 1,066 ms at 1.5. Alert on the slope of
   lag, not only its value.

   **Follow-up:** Lag is fine all day and explodes every night at 02:00. Why? — A batch job or
   backfill pushes the write rate past the replica's single-threaded apply rate ($\rho > 1$), or
   a backup or long analytics query on the replica steals I/O. Throttle batch writers on replica
   lag (gh-ost style), enable parallel apply, and move analytics to a dedicated replica.

   </details>

4. [Senior] Define read-your-writes and give two implementations.
   <details><summary>Answer</summary>

   Users always see their own completed writes. Read from the leader for a window after a write,
   or keep the write's LSN/GTID and read only from replicas that applied it (else the leader).
   Measured 2 ms after a write: 70% stale from random followers, 0% with the token, 37% of those
   reads sent to the leader. Cross-device needs the token in a server-side session.

   **Follow-up:** The user writes on a phone and reads on a laptop. Does the LSN token still
   work? — Only if the token lives in server-side state keyed by user (a session store or
   cache), not in one device's cookie. Otherwise route that user's reads to the leader for a
   short window after any write, using a per-user last-write LSN stored centrally.

   </details>

5. [Senior] Monotonic reads vs consistent prefix, and their fixes?
   <details><summary>Answer</summary>

   Monotonic reads: a user never sees time go backwards; fix with sticky replicas or a max-seen-LSN
   (22% → 0). Consistent prefix: causally related writes in different partitions appear out of
   order (answer before question); fix with one partition/log or dependency tracking (11% → 0).

   **Follow-up:** The sticky replica dies. What happens to monotonic reads? — The user fails
   over to another replica that may be further behind, and time goes backwards. Have the client
   carry the highest LSN it has seen; the new replica serves only once it has applied that LSN
   (wait briefly or fall back to the leader).

   </details>

6. [Staff] Walk through a failover and name four hazards.
   <details><summary>Answer</summary>

   Detect (timeout), choose (most up-to-date follower), reconfigure and fence the old leader.
   Hazards: lost acked writes (async); wrong leader (up to 575 lost in the check); split brain
   (fix: epochs/fencing); reused auto-increment IDs; flapping from short timeouts.

   **Follow-up:** The old leader is partitioned, not dead. How do you stop it writing? —
   Fencing: the new leader gets a higher epoch from a consensus service and storage or clients
   reject writes with an older one; or the old leader holds a lease and stops serving when it
   expires (which assumes bounded clock drift). STONITH (power off the old node) is the blunt
   version.

   </details>

7. [Senior] Why does R + W > N make a read see the latest acked write?
   <details><summary>Answer</summary>

   Any $R$ and $W$ nodes out of $N$ share at least $R + W - N \ge 1$ node (pigeonhole), which has
   the write; versions pick it. Check: R2W2 and R1W3 had 0 stale reads of 300; R1W1 had 74.

   **Follow-up:** N=3, R=2, W=2, and a node holding the latest value is replaced by a fresh
   empty node. Does the guarantee hold? — No: until the new node is repaired only one of three
   replicas has the value, and a read quorum of the other two misses it. Stream the range from
   the surviving replicas before the new node counts toward any quorum.

   </details>

8. [Staff] Why is R + W > N still not linearizable?
   <details><summary>Answer</summary>

   Sloppy quorums; a write concurrent with reads lets one reader see new and a later one old (fix:
   ABD read write-back); failed writes are not rolled back; a replica with the new value is rebuilt
   from a stale one; LWW clock skew drops acked writes. Use consensus for linearizability.

   **Follow-up:** Can you get linearizable reads and writes without consensus? — For a single
   read/write register, yes: ABD reads write the newest value back to a quorum before
   returning, and writes first read a quorum to pick a higher timestamp (two round trips each).
   Compare-and-set, uniqueness and transactions still need consensus.

   </details>

9. [Senior] Sloppy quorums and hinted handoff: what and at what cost?
   <details><summary>Answer</summary>

   Down home replicas are replaced by the next healthy ring nodes, which hold the write with a hint
   and hand it off later. Availability when each node is down with probability 20%: strict N3W2 0.896
   (0.890 simulated), sloppy 1.000. Cost: no quorum-overlap guarantee until handoff; hints expire
   (Cassandra: 3 h by default).

   **Follow-up:** A node is down for 4 hours. What breaks with hints? — Cassandra stops storing
   hints after `max_hint_window` (3 h), so the node returns missing writes and reads at ONE can
   be stale until repair runs; the replay of hours of hints can also overload it on return. Run
   repair after long outages and throttle hint delivery.

   </details>

10. [Staff] How does a Merkle tree cut anti-entropy cost, and what does depth trade off?
    <details><summary>Answer</summary>

    Compare roots, descend only into differing subtrees: at most $1 + 2dD$ hashes in $D+1$ round
    trips instead of $n$. 50,000 keys, depth 14: one difference costs 29 hashes and 8 keys. Too
    shallow means many keys per leaf (depth 10 shipped 93,926 keys for 3,000 differences, more
    than naive); too deep costs memory and rebuild time.

    **Follow-up:** After a bad disk, 30% of keys differ. Is a Merkle tree still the right tool?
    — No: with many differences the tree exchange approaches a full transfer (depth 10 already
    shipped more than naive at 3,000 differences). Rebuild the replica by streaming the range
    from healthy copies, then go back to Merkle trees for small drift.

    </details>

11. [Senior] What is a tombstone and how do deleted values come back?
    <details><summary>Answer</summary>

    A delete marker. If it is purged (`gc_grace_seconds`, 10 days by default in Cassandra) before
    a replica that missed the delete is repaired, repair copies the old value back. Repair more
    often than the grace period.

    **Follow-up:** Why not simply keep tombstones forever? — Every read must scan past them: a
    delete-heavy table (a queue) turns reads into tombstone scans, and Cassandra warns at 1,000
    and aborts at 100,000 tombstones per read by default. Prefer TTLs with time-window
    compaction and avoid queue-like delete patterns.

    </details>

12. [Staff] A hot key is written every 1 ms via 5 nodes with up to 2 ms of clock skew. How many writes
    does LWW lose?
    <details><summary>Answer</summary>

    Small-ratio formula: $(1-\frac{1}{n}) \cdot \frac{s}{6G} = 0.8 \times 2/6 = 0.27$, so 27% (an
    overestimate at $s/G = 2$); the simulation averaged over offset draws gives ~20%. Tens of percent:
    use a CRDT counter or a single writer.

    **Follow-up:** Why not fix it with better NTP? — The loss scales with skew/gap, and the gap
    on a hot key shrinks as traffic grows; NTP's ~1 ms on a LAN still loses ~11% at a 1 ms gap.
    One bad clock is worse: if it runs seconds ahead, its stamps beat every write through the other
    4 of 5 nodes, and 80% of all writes are lost (if it runs seconds behind, only its own 20%). Use a
    single writer per key, a conditional write (CAS) or a CRDT counter.

    </details>

13. [Senior] Lamport vs vector clocks?
    <details><summary>Answer</summary>

    Lamport: one integer, $a \to b \Rightarrow L(a) < L(b)$ only; it ordered 55,178 of 61,382
    concurrent pairs. Vector clocks: $a \to b \Leftrightarrow V(a) < V(b)$, incomparable means
    concurrent; O(processes) per timestamp.

    **Follow-up:** Your vector clocks have grown to 5,000 entries. What happened and how do you
    fix it? — Entries were added per client instead of per coordinating replica. Dynamo bounds
    them per node and truncates the oldest pair past a threshold (about 10), at the risk of
    false concurrency; Riak's dotted version vectors keep per-node entries without losing
    updates.

    </details>

14. [Staff] What is a hybrid logical clock and why do CockroachDB and MongoDB use one?
    <details><summary>Answer</summary>

    $(l, c)$ with $l$ the largest physical time seen and $c$ a tie-breaker: causal like Lamport,
    within the clock skew of real time (18 ms max with 20 ms skew), 64 bits. Good for MVCC
    snapshots and "as of" reads, if skew is bounded (CockroachDB enforces a max offset).

    **Follow-up:** One node's clock jumps 2 s ahead. What does HLC do? — Every node that hears
    from it adopts the larger time, so the whole cluster's HLC runs up to 2 s ahead of physical
    time and MVCC timestamps land in the future. That is why CockroachDB enforces a maximum
    clock offset and makes a node whose clock exceeds it shut itself down: monitor NTP offsets,
    not just HLC.

    </details>

15. [Staff] Siblings and version vectors: how do they work, and what goes wrong with deletes?
    <details><summary>Answer</summary>

    A write with context V dominates V; two writes from the same context are concurrent, so both
    are kept and returned; the client merges and writes with the merged context. Union merges
    resurrect deleted items; use an OR-Set.

    **Follow-up:** One key has 100 siblings. What happened and what do you do? — Clients are
    writing blind (no context), or a retry loop rewrites without reading, so each write is
    concurrent with all the others. Cap siblings and alert, fix clients to read-modify-write
    with the context, and move the value to a mergeable type.

    </details>

16. [Senior] What makes a state-based CRDT, and why does each law matter?
    <details><summary>Answer</summary>

    Merge is commutative (any order), associative (any grouping, gossip relays) and idempotent
    (duplicates harmless). Breaking idempotence (merge = sum) made the counter wrong in 184/200
    runs, by up to 11.8×.

    **Follow-up:** Your state-based CRDT is 50 MB and gossiped every second. Now what? —
    Shipping full state costs O(state) per exchange. Ship deltas (delta-state CRDTs keep the
    semilattice guarantees on small fragments) or operations with causal delivery, and compact
    tombstones once every replica has seen them (causal stability).

    </details>

17. [Staff] Can a CRDT enforce "balance never below zero"?
    <details><summary>Answer</summary>

    No: two replicas at 100 each accept −80; both valid locally, merged −60. The invariant is not
    invariant-confluent, so withdrawals need a leader, escrow (pre-split balance) or consensus.
    Deposits can stay coordination-free.

    **Follow-up:** Design the escrow. — Split the balance into per-replica allowances (100 as 50
    + 50); each replica spends locally up to its share with no coordination, and only a replica
    that runs low coordinates to borrow from another (a bounded counter). The invariant holds
    and the fast path stays local; the cost is occasional coordination and stranded allowance.

    </details>

18. [Staff] OT or CRDT for a Google Docs-like editor?
    <details><summary>Answer</summary>

    OT with a central server needs only TP1 (3,000/3,000 in the check) and small metadata: Google
    Docs. Without a central order it needs TP2, which simple transforms break (47/3,000 diverged).
    Sequence CRDTs converge peer-to-peer and offline, at the cost of per-character ids and
    tombstones. Online and server-centric: OT; offline-first: CRDT.

    **Follow-up:** Users edit offline for a week and come back. What breaks first? — OT must
    transform a week of operations against a week of others on the server (expensive, and
    intention is lost); a CRDT merges mechanically but the result can still read as nonsense and
    metadata has grown. Past some divergence, show the user a merge view instead of merging
    silently.

    </details>

19. [Staff] N=3, R=1, W=1, no background propagation: P(read misses the write)? Why is reality better?
    <details><summary>Answer</summary>

    $\binom{2}{1}/\binom{3}{1} = 2/3$: two of the three replicas do not have it. In reality the write
    keeps propagating after the ack: with 1 ms hops
    the read sees it 75.2% of the time immediately and 99.4% after 4 ms; heavy tails stretch it
    (99.0% only after 10 ms).

    **Follow-up:** How would you measure staleness in production? — Write canary keys with
    versions and read them back from replicas at random delays, or sample real reads and compare
    their version with the leader's, to estimate P(fresh | t) directly. Replica lag (LSN delta)
    per replica gives the same answer for single-leader systems; alert on the probability, not
    the mean.

    </details>

20. [Staff] After adding a read replica in another region, users say "my changes disappear for a few
    seconds". Diagnose and fix.
    <details><summary>Answer</summary>

    Cross-region async lag breaks read-your-writes and monotonic reads. Confirm lag at complaint
    times. Read from the leader region briefly after a user's write, or carry an LSN token and
    wait/fall back; pin sessions for monotonic reads; show optimistic local state in the UI.

    **Follow-up:** Reading from the leader after writes doubles leader CPU at peak. Now what? —
    Narrow the window (only that user, only their own data, a few seconds), and prefer the LSN
    token: wait up to ~100–200 ms for a replica to catch up before falling back to the leader.
    Optimistic local state in the client hides most of the remaining gap.

    </details>

21. [Principal] Design a multi-region active-active shopping cart.
    <details><summary>Answer</summary>

    Partition by cart id, accept writes locally, replicate asynchronously. Model the cart as an
    OR-Map of item → PN-Counter so concurrent adds/removes merge without resurrection. Checkout is
    not a CRDT operation: route it to one home region (or consensus) to reserve stock and charge
    exactly once. SLO: 99% of changes visible in every region within 1 s.

    **Follow-up:** A region is cut off for an hour; afterwards a user finds items in the cart
    that they removed elsewhere. Why, and do you prevent it? — With add-wins semantics an add
    made in the isolated region is concurrent with the remove and wins, by design; removes
    observed before the cut stay removed. Either accept and show 'restored items', or use
    remove-wins for that field; and keep tombstones longer than the longest outage you tolerate.

    </details>

22. [Staff] Phi accrual vs a fixed timeout: what does phi buy you, and where does it break?
    <details><summary>Answer</summary>

    $\varphi = -\log_{10} P(\text{a heartbeat arrives even later})$ from a window of inter-arrival
    times, so a threshold is a per-link timeout $\mu + z\sigma$. On one stationary link it equals a
    well-chosen fixed timeout (phi 8: 1,602 ms, 17.9 false suspicions/h; fixed 1,600 ms: 17.7/h).
    It wins across a fleet: one setting learns 1,023 ms on a quiet link and 1,637 ms on a GC-heavy
    one, so at equal mistakes it detects in 1,143 ms on average vs 1,600 ms for the best single
    timeout. It breaks on heavy tails: the normal model promised $10^{-8}$ and was wrong on 0.51%
    of gaps, hence Akka's acceptable pause and Cassandra's exponential model.

    **Follow-up:** The monitoring node itself freezes for 5 s in GC. What happens? — On resume
    every peer has been silent for 5 s, so every peer's $\varphi$ is huge and the node convicts the
    whole cluster. Detect local pauses and skip convictions after one (Cassandra does), and require
    corroboration from other observers before acting.

    </details>

23. [Staff] Walk through SWIM. Why ping-req, why suspicion, and what does it cost?
    <details><summary>Answer</summary>

    Each period a member pings one target (round-robin over a shuffled list); no ack in time, it
    asks $k$ others to ping it (routing around a bad link); no ack by the end of the period, it
    marks the target Suspect and piggybacks that on its pings and acks. Per-probe false suspicion
    is $(1-q^2)(1-q^4)^k$: 19% with $k = 0$ at 10% loss, 0.77% with $k = 3$. Incarnation numbers
    let a slow member refute: under 10% loss basic SWIM removed 22 of 32 healthy members in 150
    periods, with suspicion none. Detection ~1.58 periods in every large group (1.55 for 16), spread grows like $\ln n$, 2
    messages per member per period. Costs: removal waits for the suspicion timeout (~16 periods
    at $n = 32$) and views are only weakly consistent.

    **Follow-up:** The prober itself is overloaded and drops acks. What goes wrong? — It
    suspects healthy members, because the failure is local. Lifeguard (memberlist) makes a member
    that misses acks raise its own timeouts and probe less often, and lets suspicion timeouts
    shrink only as independent members confirm; HashiCorp reported over 50× fewer false positives.

    </details>

24. [Principal] Leadership wants "active-active in three regions for every service". Respond.
    <details><summary>Answer</summary>

    Ask which operations need which consistency rung, the RPO/RTO per flow, and the budget. Most
    services fit active-passive or a home region per tenant; multi-writer only for mergeable data.
    Price bandwidth (≈\$2,600/month per 50 MB/s stream at \$0.02/GB) and conflict-handling effort;
    start with one critical flow and game-day the failover.

    **Follow-up:** The CFO asks why the replication bill doubled after adding a third region. —
    Each write now crosses regions twice instead of once (r − 1 copies per write), and so does
    storage. Compress and ship logical changes, keep data that does not need to travel in its
    home region, and price every new region per GB before the launch, not after.

    </details>

25. [Principal] Leaderless (Cassandra-style) vs Raft-based SQL for a new core system. How does it
    age over three years?
    <details><summary>Answer</summary>

    Leaderless: write availability and scale, but LWW, no multi-key transactions, and a permanent
    repair/tombstone burden; uniqueness and transactions get bolted on later. Raft-based:
    linearizable ranges and transactions, simpler app code; a majority round trip per write and
    leader hot spots. Default to consensus unless partition-time write availability is a hard
    requirement and the data is append-mostly.

    **Follow-up:** Three years in on Cassandra, you need unique usernames. How, without
    migrating? — Use lightweight transactions (Paxos) for that one table and accept their extra
    round trips (four for a conditional write), or put a small consensus-backed registry (etcd,
    a Raft service) in front of sign-up with reserve-then-commit. Keep the strongly consistent
    part as narrow as the invariant.

    </details>

26. [Principal] A 2,000-node fleet uses gossip membership to build its hash ring. Every rolling
    deploy, members are declared dead, the ring rebalances and caches miss. What do you change?
    <details><summary>Answer</summary>

    Separate planned from unplanned: a deploy should send a graceful leave (or a drain flag), not
    look like a crash. Separate detection from reaction: route around a suspected node at once
    (cheap and reversible) but move ownership only after a long confirmation, the way Dynamo treats
    failures as transient and makes membership changes explicit. Check the probers' health (deploy
    CPU spikes create false suspicions), raise suspicion timeouts or turn on Lifeguard, and make
    "false removals per hour" an SLO. Do not build a new membership protocol: tune memberlist.

    **Follow-up:** Leadership also wants failure detection under 2 s. Conflict? — Yes: faster
    detection is more false positives on the same curve. Give each consumer its own threshold:
    request routing and hedging can react in 1–2 s because being wrong is cheap; rebalancing and
    failover wait for confirmation because being wrong is expensive.

    </details>

## 19. Exercises

1. **Break the counter.** Make `GCounter::merge` in `crdt.hpp` *add* the other replica's counts
   instead of taking the max. Predict which checks fail, then run `./run replication/replication_check`.
   <details><summary>Observed</summary>

   Exactly two lines fail: "G-Counter: commutative, associative, idempotent; replicas converge"
   and "PN-Counter: ..." (a PN-Counter is two G-Counters), each with **0/200** runs converged and
   value == true count in 0/200: merge is no longer idempotent, so every re-delivered state is
   counted again. Every other line, including the "merge = sum" negative control, still passes.

   </details>
2. **Break RGA.** Delete the `while` loop in `RGA::_integrate`. Predict what happens to concurrent
   inserts. Restore it and flip `>` to `<`, then explain the second failure.
   <details><summary>Observed</summary>

   Without the loop, only "RGA: replicas converge under random order and duplicate delivery"
   fails: concurrent inserts land in arrival order and only **16/300** runs converge (the
   single-writer line still passes: with one writer there is nothing concurrent to skip). With
   `<`, only "RGA with one writer == plain string editing (sequential spec)" fails (4/200
   scripts match): a new character's id is larger than every existing one, so the flipped loop
   skips past all the characters that follow its reference instead of landing right after it.

   </details>
3. **Break failover.** In `failover` (`leader_follower.hpp`), promote follower 0 instead of the most
   up-to-date one: replace `*std::max_element(have.begin(), have.end())` by `have[0]`. Which check fails,
   and why does semi-sync alone not protect you?
   <details><summary>Observed</summary>

   Only "semi-sync / sync + promote most up-to-date: no acknowledged write lost" fails (48
   failovers): semi-sync only guarantees that *some* follower has the write, and follower 0 may
   not be that one. The two failover negative controls still pass.

   </details>
4. **Break the refutation.** In `Swim::_apply` (`membership.hpp`), delete the line
   `m.incarnation = update.incarnation + 1;`, so a suspected member gossips Alive with its *old*
   incarnation. Predict which check fails and what the paused-member demo prints.
   <details><summary>Observed</summary>

   Only "negative control: basic SWIM (no suspicion) removes live members under loss;
   suspicion + incarnations removes none" fails: under 10% loss only **9 of 32** healthy members
   survive 150 periods (worse than basic SWIM's 10), because Alive at the same incarnation never
   overrides Suspect, so every suspicion runs to its timeout. The demo prints member 5 answering
   "Alive, incarnation 0" five times between 4.5 and 7.5 s, and "all 0 took the refutation".

   </details>
5. **Dynamo's same-coordinator lost update.** Add a check where two blind writes (no context) to
   one key go through the same coordinator and one silently disappears; fix it with dotted version
   vectors so both survive as siblings.
   Success criteria: with plain per-node version vectors the read after the two writes returns
   exactly 1 version (the lost update reproduced deterministically); with dotted version vectors
   it returns 2 siblings, and every existing section 6 line still passes.
6. **Delta CRDTs.** Add `GCounter::delta()` (entries changed since the last send) and gossip deltas;
   measure bytes per round vs full state for 1,000 replicas and add a convergence check.
   Success criteria (reference, ~16 bytes per entry): full state ~16 KB per message at 1,000
   replicas vs ~16 bytes per one-entry delta, so ≥ 100× fewer bytes per round; all replicas
   reach the true total within one round of full-state gossip on the same seed and fanout.
7. **OR-Map cart.** Build an OR-Map of item → PN-Counter and reproduce section 10's resurrected
   item: union-merged siblings bring it back, the OR-Map does not. Add both to the check.
   Success criteria: the union merge shows the removed item in the merged cart (1 of 1 runs of
   the scripted scenario), the OR-Map does not (0); the OR-Map passes the same law and
   convergence tests as the other CRDTs (1,200 law triples, 200/200 runs).
8. **Stronger reads.** (a) ABD: make `Cluster::get` write the newest version back to a write
   quorum before returning; construct section 6's "new then old" history, show it disappears and
   measure the latency added. (b) Causal consistency: make `consistent_prefix` carry the
   question's LSN with the answer and hide the answer until the question is visible; show 0
   violations and measure the delay.
   Success criteria: (a) 0 "new then old" pairs, at an added mean latency close to one W = 2
   of N = 3 round trip: the 2nd fastest of 3 round trips, which takes 1.82 ms on average with the
   default exponential 1 ms hops. (Exact value: a round trip of two Exp(1 ms) hops lasts longer than
   $t$ ms with probability $S(t) = (1 + t) e^{-t}$; the 2nd fastest does if at least two of the three
   do, with probability $3S^2 - 2S^3$; the area under that curve is the mean, 1.824 ms.)
   (b) answer-before-question drops from 9.6% to 0 with a mean added delay below the 5 ms mean
   follower lag.
9. **Staleness budgets.** (a) Give `pbs_consistency` a two-datacenter latency model (0.5 ms
   local, 70 ms remote) and compare a local quorum with a global quorum on staleness and write
   latency. (b) Simulate a week where each replica misses 1% of writes and no hints exist; find
   the anti-entropy interval (1 h, 6 h, 24 h) that minimizes traffic while keeping divergence
   below 0.1% of keys. Use 1 M keys, N = 3, and 0.5 writes/s spread uniformly over the keys.
   Success criteria (reference): (a) writes take ≈ 0.5 ms with a one-datacenter quorum vs
   ≈ 70 ms with a global one; under the local quorum a remote R = 1 reader misses the write until
   the ~35 ms one-way delay, under a global R + W > N quorum never. (b) A write leaves the replicas
   different unless all three got it, which happens with probability $0.99^3$. With $\lambda$ = 0.5
   writes/s and a repair every $T$ seconds, the peak divergence before a repair is
   ≈ $(1 - 0.99^3) \lambda T \approx 0.0297 \lambda T$ keys: ~53 (0.005%) at 1 h, ~320 (0.03%) at 6 h,
   ~1,280 (0.13%) at 24 h, so 6 h; the simulation lands within 10%.
10. **Lifeguard-style suspicion.** Give `Swim` a suspicion timeout that starts at
    `max_mult` × the base timeout and shrinks toward the base as independent members report the
    same suspicion (log-scaled by the number of confirmations, as memberlist does). Goal: with
    $k = 1$ and 10% loss, more than the current 23 of 32 healthy members survive 150 periods, while
    a real crash at $n = 32$ is still removed everywhere within 25 periods (today: ~16). Add both
    as checks.
11. **Phi with an exponential model.** Give `PhiAccrual` a second model (Cassandra's
    $\varphi = \Delta t / (\bar{x} \ln 10)$, chosen in the constructor) and compare it with the normal model
    on `QUIET` and `BUSY`: mistakes per hour and detection time at threshold 8. Which model's promise
    ($10^{-\varphi}$) is closer to the measured mistake rate on each link, and why?
    Success criteria (reference): exponential timeout at threshold 8 =
    $8 \ln 10 \cdot \bar{x} \approx 18.4 \bar{x}$ ≈ 18 s for ~1 s heartbeats vs 1,029 ms (quiet)
    and 1,602 ms (busy) for the normal model: ~0 mistakes/h on both links, detection 11–18×
    slower. The normal promise is too optimistic on `BUSY` (0.51% of gaps at $10^{-8}$), the
    exponential one very conservative for regular heartbeats.
12. **Design: multi-region user profiles.** 200 M users, 3 regions, 50k reads/s, 2k writes/s,
    unique usernames. Choose the consistency rung per field, replication, failover policy and a
    staleness SLO; estimate cross-region bandwidth cost. One page with [`../principal/`](../principal/)
    templates.

    Success criteria:
    - Names a rung per field (e.g. username linearizable, bio eventual, avatar URL read-your-writes)
      and says what each costs per write.
    - Cross-region bandwidth with the arithmetic and \$/month at a stated \$/GB. Reference: 2,000
      writes/s × ~1 KB per change × 2 other regions = 4 MB/s ≈ 10.4 TB/month ≈ \$207/month at
      \$0.02/GB; the bill is small, so the decision rests on latency and consistency, not cost.
    - Failover policy states RPO and RTO per region loss and who (human or automation) promotes.
    - Staleness SLO is phrased as a probability at a time ("99% of profile edits visible in every
      region within 1 s") with how you will measure it.
    - Scores >= 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
13. **Design: offline-first notes sync.** Compare per-note LWW, per-paragraph LWW and a sequence
    CRDT for notes edited offline for days; estimate CRDT metadata per 10,000 edits and a
    tombstone-compaction policy. One page.

    Success criteria:
    - Shows one concrete lost-edit scenario for each LWW option and says how often it happens for
      the stated usage.
    - CRDT metadata estimate with the arithmetic. Reference: 10,000 inserted characters × ~16
      bytes per id (8-byte Lamport counter + 8-byte replica id) ≈ 160 KB of ids for ~10 KB of
      text (16×); the ids of deleted characters (say 3,000, ≈ 48 KB) stay as tombstones until
      compaction instead of being freed.
    - Compaction policy names the condition (every device has seen the delete) and what happens to
      a device that has been offline longer than the retention.
    - Names the trade-off chosen (simplicity vs no lost edits) and when you would revisit it.
    - Includes a rollback plan if the CRDT format has to change after launch.

## 20. Resources

- DeCandia et al., *Dynamo: Amazon's Highly Available Key-value Store*, SOSP 2007.
  <https://www.allthingsdistributed.com/files/amazon-dynamo-sosp2007.pdf>
- Elhemali et al., *Amazon DynamoDB: A Scalable, Predictably Performant, and Fully Managed NoSQL
  Database Service*, USENIX ATC 2022. <https://www.usenix.org/conference/atc22/presentation/elhemali>
- Verbitski et al., *Amazon Aurora: Design Considerations for High Throughput Cloud-Native
  Relational Databases*, SIGMOD 2017.
- Lakshman and Malik, *Cassandra: A Decentralized Structured Storage System*, ACM SIGOPS OSR 2010.
- Bailis, Venkataraman, Franklin, Hellerstein and Stoica, *Probabilistically Bounded Staleness for
  Practical Partial Quorums*, VLDB 2012.
- Lamport, *Time, Clocks, and the Ordering of Events in a Distributed System*, CACM 1978.
- Kulkarni, Demirbas et al., *Logical Physical Clocks* (hybrid logical clocks), OPODIS 2014.
- Corbett et al., *Spanner: Google's Globally-Distributed Database*, OSDI 2012.
  <https://www.usenix.org/conference/osdi12/technical-sessions/presentation/corbett>
- Terry et al., *Session Guarantees for Weakly Consistent Replicated Data*, PDIS 1994.
- van Renesse and Schneider, *Chain Replication for Supporting High Throughput and Availability*,
  OSDI 2004.
- Shapiro, Preguiça, Baquero and Zawirski, *Conflict-free Replicated Data Types*, SSS 2011.
- Roh, Jeon, Kim and Lee, *Replicated abstract data types: Building blocks for collaborative
  applications* (RGA), JPDC 2011.
- Nichols, Curtis, Dixon and Lamping, *High-latency, low-bandwidth windowing in the Jupiter
  collaboration system*, UIST 1995.
- Kleppmann, Gomes, Mulligan and Beresford, *Interleaving anomalies in collaborative text
  editors*, PaPoC 2019.
- Bailis et al., *Coordination Avoidance in Database Systems*, VLDB 2015 (invariant confluence).
- Preguiça, Baquero, Almeida, Fonte and Gonçalves, *Dotted Version Vectors*, 2010 (arXiv).
- Martin Kleppmann, *Designing Data-Intensive Applications*, O'Reilly 2017, chapters 5 and 9.
- Evan Wallace, *How Figma's multiplayer technology works*, Figma blog, 2019.
  <https://www.figma.com/blog/how-figmas-multiplayer-technology-works/>
- John Graham-Cumming, *How and why the leap second affected Cloudflare DNS*, Cloudflare blog,
  2017. <https://blog.cloudflare.com/how-and-why-the-leap-second-affected-cloudflare-dns/>
- GitHub, *October 21 post-incident analysis*, GitHub Blog, 2018.
- Das, Gupta and Motivala, *SWIM: Scalable Weakly-consistent Infection-style Process Group
  Membership Protocol*, DSN 2002. <https://www.cs.cornell.edu/projects/Quicksilver/public_pdfs/SWIM.pdf>
- Hayashibara, Défago, Yared and Katayama, *The φ Accrual Failure Detector*, SRDS 2004 (JAIST
  research report IS-RR-2004-010).
- Dadgar, Phillips and Currey, *Lifeguard: Local Health Awareness for More Accurate Failure
  Detection*, 2017. <https://arxiv.org/abs/1707.00788>
- Chandra and Toueg, *Unreliable Failure Detectors for Reliable Distributed Systems*, JACM 1996.
- van Renesse, Minsky and Hayden, *A Gossip-Style Failure Detection Service*, Middleware 1998.
- Huang et al., *Gray Failure: The Achilles' Heel of Cloud-Scale Systems*, HotOS 2017.
