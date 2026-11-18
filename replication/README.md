# Replication: copies that disagree, and how leaders, quorums, clocks and CRDTs reconcile them

In this folder you build replication from scratch: a single-leader log with followers that lag and
failovers that lose acknowledged writes, a Dynamo-style leaderless store with N/R/W quorums,
vector-clock siblings, sloppy quorums, hinted handoff, read repair and Merkle-tree anti-entropy,
the clocks that order events (Lamport, vector, hybrid logical), and the CRDTs that let replicas
accept writes with no coordination at all (counters, registers, sets, and RGA for collaborative
text, compared with operational transformation). Everything runs on a simulated network with
simulated time. No Cassandra, no Riak, no Yjs, no library: you see every line, and a check proves
every claim.

> **Prerequisite:** [`../partitioning/`](../partitioning/) (the consistent-hashing ring that
> decides which N nodes hold a key; this folder reuses the idea in `leaderless.py`),
> [`../storage_engines/`](../storage_engines/) (the write-ahead log that single-leader replication
> ships), [`../databases/`](../databases/) (transactions and isolation, which replication lag
> quietly weakens). Next: [`../consensus/`](../consensus/) turns "the most up-to-date follower
> wins" into a protocol that cannot lose acknowledged writes.
>
> **Used by:** [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md)
> (the whole Dynamo design), [`../interviews/04-unique-id-generator.md`](../interviews/04-unique-id-generator.md)
> (clocks, skew), [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md) (ordering,
> multi-device sync), [`../interviews/11-file-sync.md`](../interviews/11-file-sync.md) (offline
> edits and conflicts), [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md)
> (leader/follower logs, ISR, acks), [`../interviews/20-collaborative-editor.md`](../interviews/20-collaborative-editor.md)
> (CRDT vs OT), [`../interviews/25-distributed-cache.md`](../interviews/25-distributed-cache.md)
> (replica reads and failover).

## Files

| File | What it teaches |
|------|-----------------|
| `leader_follower.py` | Single-leader replication as a discrete-event simulation (`simulate`): a log with LSNs, followers with network delay and one apply thread, **async / semi-sync / sync** acks, a semi-sync timeout that degrades to async, replication stalls; `failover` counts lost acknowledged writes; lag anomalies and fixes (`read_your_writes` with an LSN token, `monotonic_reads`, `consistent_prefix`); statement vs row logs; `bootstrap_follower`. |
| `leaderless.py` | A Dynamo-style `Cluster` on a simulated network: ring with virtual nodes, per-call **N/R/W**, vector-clock `Version`s and **siblings**, **sloppy quorum + hinted handoff**, **read repair**, Merkle `anti_entropy`; `pbs_consistency` (PBS), its closed form, `cluster_consistency`, `write_availability`. |
| `merkle.py` | `MerkleTree` (build, O(depth) `update`) and `diff`, which counts every hash and key sent. |
| `clocks.py` | `SkewedClock`, `LamportClock`, vector clocks (`vc_compare`), the hybrid logical clock `HLC`, `random_history` with brute-force `happens_before_matrix`, `lww_lost_writes`. |
| `crdt.py` | `GCounter`, `PNCounter`, `LWWRegister`, `MVRegister`, `ORSet`; the sequence CRDT **`RGA`**; `ot_transform` for comparison; `gossip_rounds`. |
| `replication_check.py` | 35 checks in ~7 s against brute force, closed forms and invariants, with **8 negative controls**. |
| `quorum_visual.py` | Message-by-message walkthrough: a W=2 write with a node down, hinted handoff, a missed write, an R=2 read that repairs it. |
| `make_figures.py` → `images/` | The 9 figures below, from the module's own simulations (~40 s). |

### Suggested order

1. Read sections 1–2. Run `python replication/leader_follower.py` (~1.5 s): compare the slow
   follower's lag with the others, then the lost writes per replication mode.
2. Read sections 3–4, with `failover` and `read_your_writes` in `leader_follower.py` open.
3. Read sections 5–6. Run `python replication/quorum_visual.py` and press Enter through the five
   steps: one write, one handoff, one repair.
4. Read sections 7–8. Run `python replication/leaderless.py` (~1 s) and
   `python replication/merkle.py` (~6 s).
5. Read sections 9–10 with `python replication/clocks.py`, then 11–12 with
   `python replication/crdt.py` (each < 1 s).
6. Run `python replication/replication_check.py` (~7 s): every claim so far, checked.
7. Read sections 13–16, then answer the interview questions out loud and do the exercises.

Redraw the pictures with `python replication/make_figures.py` (~40 s). Every number below was
printed by these scripts or by `make_figures.py` with fixed seeds; rerun them and you get the same
numbers. Where a figure and a demo script run the same experiment with different seeds or sizes
(e.g. the failover losses: 1,016 and 803 in the figure, 1,030 and 810 in `leader_follower.py`),
the text quotes the figure.

---

## 1. Why replicate, and why copies disagree

You keep copies on several machines for **durability** (a disk dies; 3 copies is the common
default in HDFS, Cassandra and Kafka), **availability** (a node is rebooted; others serve),
**latency** (a copy near the user: ~1 ms in-zone vs ~70–150 ms across an ocean) and **read
throughput** (followers serve reads). If each replica is independently up with probability $a$,
at least one of $n$ is up with probability $1 - (1-a)^n$: with $a = 0.99$, two give 0.9999 and
three 0.999999. The catch is *independently*: a shared rack switch, region control plane or
buggy binary correlates failures, which is why Aurora (section 14) spreads 6 copies over 3 zones.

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

`leader_follower.simulate` models this: Poisson writes; each follower receives entry $i$ after
0.5 ms + Exp(1 ms) but never before entry $i-1$, and applies it with one thread at ~0.3 ms each:

```python
# leader_follower.py, simulate()
arrive = c + net_ms + rng.expovariate(1.0 / net_tail_ms)
last_r = max(last_r, arrive)                                     # the log is received in order
last_a = max(last_a, last_r) + cost * rng.uniform(0.5, 1.5)      # one apply thread
...
    ack.append(min(first, c + semisync_timeout_ms))              # semi-sync: timeout -> ack anyway
```

At 1,000 writes/s with three followers, async adds 0 ms, semi-sync 2.39 ms p50 / 6.4 ms p99, and
sync-all 4.2 ms p50 / 9.47 ms p99: waiting for the slowest of $n$ is the tail amplification of
[`../estimation/`](../estimation/).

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

![Replication lag CDF and lag vs write rate](images/replication_lag.png)

**What to look at:** left, lag (apply time − commit time) at 1,000 writes/s: the normal
followers have p50 2.3 ms and p99 6.4–6.8 ms; follower 0, with a 2.5× slower apply thread, has
p50 4.3 ms and p99 11.2 ms. Right, as the write rate rises, the normal follower (capacity ~3.3
writes/ms) stays bounded (p99 6.0 → 13.7 ms from 0.5 to 3.1 writes/ms). The slow follower
(capacity ~1.3 writes/ms) has p99 10.8 ms at 1.0 writes/ms, then **1,066 ms** at 1.5 and 3.0 s at
2.0 within a 6-second run, still growing. Lag is a queue with utilization $\rho = \lambda \cdot s$
(write rate × apply cost): a few ms at $\rho = 0.75$, unbounded at $\rho > 1$.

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
| **Wrong leader** | a lagging follower is promoted over a more up-to-date one (`promote="random"`) |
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

![Lost writes at failover and the cost of durability](images/failover_tradeoff.png)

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
\text{acked writes lost} \approx \lambda_{\text{write}} \times \text{unreplicated window}
```

At 1,000 writes/s and the 43 s partition of the GitHub 2018 incident (section 14), that is
tens of thousands of writes. The choice is not "lose data or not"; it is **"during a partition,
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

![Read-your-writes, monotonic reads and consistent prefix](images/lag_anomalies.png)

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

```python
# leader_follower.py, read_your_writes()
if lsn_token:
    fresh = [f for f in range(n_f) if run.applied_lsn(f, t) >= lsn]
    if not fresh:
        to_leader += 1          # nobody has my write yet: read from the leader
        continue
    f = rng.choice(fresh)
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
whichever node stamped the write. `clocks.lww_lost_writes` sends **causally ordered** writes
(each client read the previous value) through 5 nodes with clock offsets spread over `skew` ms and
counts writes discarded because an earlier write carries a later stamp, after the client got "OK".

![Last-writer-wins lost writes vs clock skew](images/lww_skew.png)

**What to look at:** the fraction of writes lost depends only on the ratio skew / gap (each point
is the mean over 40 random draws of the five node offsets; a single draw can be off by 2× or
more, depending on how far apart the offsets happen to land). With one write every 10 ms, a 1 ms
skew loses 1.25% of writes, 10 ms loses 11%, 100 ms loses 49%; with one write every second, the
same 1.25% needs 100 ms of skew. The curves are the same curve shifted by 10×, and the dashed
lines (the formula below) sit on them while skew ≪ gap. A hot key written every millisecond (a
counter, a "last seen" field) loses **about 11% of its writes with 1 ms of skew**, which is inside
normal NTP error. A cold key written once an hour is practically safe.

The approximation: two consecutive writes land on different nodes with probability
$1 - \frac{1}{n}$; their clock offsets differ by $D = o_1 - o_2$, which for offsets uniform on a
window of width $s$ has $E[D^+] = s/6$; the second write is lost if it arrives within $D^+$ of
the first, which for exponential gaps with mean $G$ and $s \ll G$ has probability $\approx D^+/G$:

```math
P(\text{lost}) \approx \left(1 - \frac{1}{n}\right) \cdot \frac{s}{6\,G}
```

Averaged over the figure's 40 offset draws at $s/G = 0.1$, the simulation measures 1.25%; the
formula gives $0.8 \times 0.1 / 6 = 1.33\%$. (`python replication/clocks.py` prints the same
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

**The quorum condition.** If $R + W > N$, every read quorum overlaps every write quorum: by the
pigeonhole principle, $R$ readers and $W$ writers chosen from $N$ nodes share at least
$R + W - N \ge 1$ node. That node has the latest acknowledged write, and version numbers tell the
reader which reply is newest.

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

`Cluster.put` sends to every target and runs the simulated network until $W$ acks arrive; the
other messages stay in flight and land later.

| Configuration (N=3) | Reads | Writes | Tolerates for reads / writes | Use when |
|---|---|---|---|---|
| R=2, W=2 | 2 replies | 2 acks | 1 node down / 1 node down | the balanced default (Dynamo's typical (3,2,2)) |
| R=1, W=3 | fast, 1 reply | slow, all 3 | 2 down / 0 down | read-heavy, rare writes |
| R=3, W=1 | slow | fast | 0 down / 2 down | write-heavy, rare reads, needs strong reads sometimes |
| R=1, W=1 | fast | fast | 2 / 2 | caches, metrics: staleness acceptable (section 7) |

The check runs 300 read-modify-write cycles through a 5-node cluster: with R=2, W=2 and with R=1,
W=3, **0** reads miss the latest write; with R=1, W=1 (R + W = N), **74 of 300** do.

**Watch it happen:** `python replication/quorum_visual.py` prints every message. An excerpt of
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
2012) asked the operational question: *if I read $t$ ms after a write committed, what is the
probability that I see it?* Their WARS model treats each message as a random latency: **W**rite
to replica $i$, **A**ck back, **R**ead request, **S**end of the reply. The write commits when the
$W$-th ack arrives; the read uses the first $R$ replies; it is consistent if any of those replicas
had received the write before serving the read. `leaderless.pbs_consistency` is that model by
Monte Carlo.

![PBS: probability of a consistent read vs time since commit](images/pbs_staleness.png)

**What to look at:** left, every hop exponential with mean 1 ms. **R=1, W=1** returns the write
75.2% of the time if the read starts the instant the write commits, 91.1% after 1 ms, 97.4%
after 2 ms, 99.4% after 4 ms. **R=1, W=2** starts at 91.2%; **R=2, W=1** at 96.2% and is
above 99.6% after 1 ms. The dashed lines (R + W > N) are at 100% for every $t$. Right, a heavy-
tailed (Pareto) latency where most messages are fast and a few are very slow: R=1, W=1 starts
*higher* (89.8%, because most writes land fast) but converges *slower*: still only 99.0% after
10 ms, because a write stuck behind a slow message stays invisible for a long time. Your
staleness is decided by your tail latency, not your median.

**A closed form to check against.** Without background propagation (only the $W$ acked replicas
ever get the write), a uniformly random read quorum misses all of them with probability

```math
P(\text{stale}) = \frac{\binom{N-W}{R}}{\binom{N}{R}}
\qquad\text{e.g. } N=5, R=2, W=2:\quad \frac{\binom{3}{2}}{\binom{5}{2}} = \frac{3}{10}
```

so $P(\text{consistent}) = 0.700$; the Monte Carlo measures 0.702. And the model agrees with the
real `Cluster` (which sends real simulated messages): for N=3, R=1, W=1, $t$ = 0.5 ms the model
gives 0.849 and the cluster 0.839 (1,500 trials, well within sampling error). That is the check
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
local copy (steps 2–3 of `quorum_visual.py`).

![Write availability: strict vs sloppy quorum](images/quorum_availability.png)

**What to look at:** each node is independently down with the x-axis probability. A strict
quorum with N=3, W=2 succeeds with the binomial probability
$\sum_{k \ge W} \binom{N}{k} (1-p)^k p^{N-k}$: 0.972 at $p$ = 0.1 (formula 0.972), 0.890 at 0.2,
0.50 at 0.5. W=3 is much worse: 0.725 at 0.1, 0.50 at 0.2. A sloppy quorum on a 10-node ring
only needs any 2 healthy nodes: 1.000 up to $p$ = 0.3, and 0.99 even at 0.5. The grey dotted
lines are the closed form; the simulation sits on them.

The price: a sloppy write's acks may come from nodes no strict read will ask, so **R + W > N no
longer guarantees overlap** until the hints are delivered. Cassandra stops collecting hints for a
node after it has been down longer than `max_hint_window` (3 hours by default); after that only
read repair and anti-entropy can fix it. Riak lets clients demand primary replicas (`pr`/`pw`);
in Cassandra, hints count toward the consistency level only at `ANY`.

### Read repair (on every read)

When a read sees replies with different versions, the coordinator writes the newest version back
to the stale replicas (the excerpt in section 6). It is free for hot keys and useless for keys
nobody reads. The check makes replica A miss a write, reads with R=3, and verifies A is repaired
(`A had ['old'], now ['new']`). `_on_read_reply` also repairs replicas whose reply arrives
*after* the client has its answer, as the Dynamo paper describes.

### Anti-entropy with Merkle trees (hours to days)

For keys nobody reads, a background job compares replicas. Comparing every key costs $O(n)$ per
replica pair every run. A **Merkle tree** hashes the key space hierarchically: leaf $i$ is the
hash of all keys whose hash falls into bucket $i$, each inner node hashes its two children, the
root summarizes the whole replica. Two replicas compare roots; if they differ they descend only
into differing children:

```python
# merkle.py, diff()
for level in range(a.depth + 1):
    hashes += len(frontier)
    differing = [i for i in frontier if a.node(level, i) != b.node(level, i)]
    if level == a.depth:
        frontier = differing
        break
    frontier = [c for i in differing for c in (2 * i, 2 * i + 1)]
```

With $d$ differing keys and depth $D$, at most $1 + 2dD$ hashes cross the network, in $D + 1$
round trips, then only the keys in differing leaves.

![Merkle anti-entropy cost vs number of differing keys](images/merkle_exchanges.png)

**What to look at:** two replicas of 50,000 keys. With depth 14 (16,384 leaves, ~3 keys per
leaf), **1 differing key costs 29 hashes and 8 keys** instead of 50,000 hashes; 100 differing keys
cost 1,479 hashes and 694 keys; 1,000 cost 8,559 hashes and 7,154 keys. With depth 10 (1,024
leaves, ~49 keys per leaf) the hashes are cheaper but every differing leaf ships ~100 keys: 3,000
differences ship **93,926 keys, more than the naive 50,000**. Pick the depth so a leaf holds a
handful of keys, and run repair often enough that $d$ stays small: Merkle trees win when replicas
are *mostly* in sync.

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
leap seconds, so measure durations with a monotonic clock (Cloudflare's 2017 outage, section 14).

So systems order events **logically**. Lamport (1978) defined **happens-before** ($a \to b$): same
process in order, or send before its receive, or transitively. If neither $a \to b$ nor
$b \to a$, the events are **concurrent**: neither can "win" on causal grounds.

| Clock | State | Guarantee | Cannot |
|---|---|---|---|
| **Lamport** | 1 integer: tick; on receive `max(local, msg) + 1` | $a \to b \Rightarrow L(a) < L(b)$ | detect concurrency |
| **Vector clock** | 1 integer per process; merge = pointwise max | $a \to b \Leftrightarrow V(a) < V(b)$; incomparable = concurrent | stay small with many writers |
| **Hybrid logical (HLC)** | (max wall time seen $l$, counter $c$) | $a \to b \Rightarrow HLC(a) < HLC(b)$ and $l - pt \le$ skew | detect concurrency |
| **TrueTime** (Spanner) | interval $[t-\varepsilon, t+\varepsilon]$ from GPS + atomic clocks | non-overlapping intervals are ordered in real time | work without special hardware; commits wait ~$\varepsilon$ |

`python replication/clocks.py` runs the first three side by side:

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
definition on **all 117,000 event pairs**; Lamport and HLC respect $a \to b \Rightarrow ts(a) <
ts(b)$ on all of them; Lamport orders **55,178 of 61,382 concurrent pairs**, meaninglessly. That
is why Dynamo used vector clocks.

### Hybrid logical clocks

Vector clocks grow with the number of writers; Lamport clocks are unrelated to real time, so you
cannot ask for "a snapshot as of 10:00:00". HLC (Kulkarni et al., 2014) fits in 64 bits:

```python
# clocks.py, HLC.receive()
new_l = max(self.l, ml, pt)
if new_l == self.l and new_l == ml:
    c = max(self.c, mc) + 1
elif new_l == self.l:
    c = self.c + 1
elif new_l == ml:
    c = mc + 1
else:
    c = 0
```

![HLC drift from physical time](images/hlc_drift.png)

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
write. `python replication/leaderless.py` does exactly this:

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
  both problems. `leaderless.py` uses per-node entries like Dynamo; exercise 6 asks you to break
  it.
- **Sibling explosion.** A client that keeps writing without first reading creates a new sibling
  each time. Production stores cap siblings and log loudly.

## 11. CRDTs: replicas that converge by construction

**The problem.** Siblings push conflict resolution onto every client. A **conflict-free replicated
data type (CRDT)** puts it in the type: replicas update locally with no coordination, exchange
state in any order, any number of times, and are **guaranteed to converge** once they have seen the
same updates (Shapiro et al., 2011). A state-based CRDT's merge must be a semilattice join:

```math
a \sqcup b = b \sqcup a \qquad (a \sqcup b) \sqcup c = a \sqcup (b \sqcup c) \qquad a \sqcup a = a
```

Commutativity tolerates reordering, associativity any grouping (gossip relays), idempotence
duplicates and retries. The G-Counter: one slot per replica, each increments only its own, merge
is the pointwise max:

```python
# crdt.py, GCounter
def merge(self, other: "GCounter") -> "GCounter":
    out = dict(self.counts)
    for k, v in other.counts.items():
        out[k] = max(out.get(k, 0), v)
    return GCounter(out)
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

**What the check proves.** For each of the five state-based types, 1,200 random triples of
reachable states satisfy all three laws, and **200/200** runs with random, stale, duplicated,
reordered delivery converge (counters to the exact count). The negative control is a merge that
*adds* the other replica's counts: commutative and associative but not idempotent, it is wrong in
**184 of 200 runs, by up to 11.8×**, the classic bug of a non-idempotent merge behind an
at-least-once transport. **Op-based** CRDTs ship operations instead (smaller), but need
exactly-once (or deduplicated) causal delivery; RGA below is one.

![Gossip rounds to converge vs fanout](images/crdt_gossip.png)

**What to look at:** every replica starts with one update (a grow-only set, merge = union) and
pushes its state to `fanout` random peers per round. With 1,000 replicas: 20.4 rounds at fanout
1, 12.4 at 2, 7.6 at 4, 5.0 at 8. Ten times more replicas (100 → 1,000) costs only ~7 more rounds
at fanout 1 (13.2 → 20.4): logarithmic. Losing 30% of messages costs ~50% more rounds at fanout 1
and ~40% at fanout 8, never correctness. Cassandra membership, Serf/Consul (SWIM) and Riak's ring
state spread this way.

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

```python
# crdt.py, RGA._integrate()
i = self._index(after) + 1
while i < len(self.elems) and self.elems[i][0] > new_id:
    i += 1                      # skip concurrent inserts with larger ids (and their subtrees)
self.elems.insert(i, [new_id, char, False])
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
server-ordered LWW per property is simpler. That is Figma's choice (section 14).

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

## 14. Case studies

### Amazon Dynamo: the always-writeable shopping cart

**Context:** Amazon's internal key-value store behind the shopping cart, with SLAs stated at the
99.9th percentile.

**Problem:** A failed "add to cart" loses revenue: writes had to succeed during node failures and
partitions, even if copies diverged.

**What they did:** Sections 6–10: consistent hashing with virtual nodes, per-service (N, R, W)
(typically (3, 2, 2)), sloppy quorums + hinted handoff, vector clocks with client-merged
siblings, read repair, Merkle anti-entropy, gossip membership. Toy: `leaderless.py`, `merkle.py`.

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

## 15. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing a replication scheme | picks a database and its default replication | maps each operation to the consistency rung it needs (section 13) | states which failure each choice survives, what it loses (writes or availability), and who decided that trade-off |
| Failover | "the replica takes over" | semi-sync/quorum commit, fencing, tested runbooks | quantifies lost writes as λ × window, decides human vs automatic per blast radius, rehearses it (game days) |
| Conflicts | LWW by default | version vectors or CRDTs where conflicts are real | designs the data model so conflicts cannot occur (single writer per key, append-only, unique ids) |
| Cost | 3 replicas | read replicas sized to read QPS, cross-AZ traffic budgeted | prices cross-region replication bandwidth and storage per year and kills replicas nobody reads |
| Operability | dashboards for lag | alerts on lag growth rate, repair completion, hint backlog | owns the SLO of staleness ("99% of reads within 1 s of the write") and measures it in production |

- **Durability is a promise with a number.** "Acked = on 2 machines in 2 AZs" is a design
  decision; "acked = in one process's memory" is a future incident. Put it in the API contract.
- **Cross-region replication costs money every second.** Inter-region transfer is billed per
  GB; at an assumed \$0.02/GB, a 50 MB/s replication stream is $50 \times 86{,}400 \times 30 / 1024
  \approx 127{,}000$ GB/month ≈ \$2,500/month per destination region, before storage. Multiply by
  regions and replicas before saying "active-active everywhere".
- **Decisions age.** LWW on a counter in year 1 is "the balance is wrong" in year 3: loss scales
  with skew/gap and the gap shrinks as traffic grows (section 5). Revisit at every 10× of writes.
- **Migration paths.** Moving from async to semi-sync, or from single-region to multi-region, is a
  dual-write + backfill + verify + cutover project ([`../architecture/`](../architecture/)). Plan
  the verification (checksums, Merkle comparisons) before the cutover, not after.
- **Ownership.** Repair, failover and clock sync belong to the platform; merge functions to the
  product. Incidents happen in the gap.
- **The question behind the question.** "How would you replicate this?" usually means "do you
  know what you lose during a partition, and did you choose it on purpose?"

## 16. Practical tips, debugging and common interview mistakes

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
- **Mistakes that cost points in interviews:** saying "eventually consistent" without a bound;
  claiming R + W > N is linearizable; ignoring failover data loss with async replication; using
  wall-clock timestamps to order events; proposing multi-leader without a conflict strategy;
  proposing CRDTs for a constraint like "no overselling"; forgetting that read replicas add lag
  anomalies.

## 17. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. Why replicate? Give the reasons and the cost of each.
   <details><summary>Answer</summary>

   Durability (costs storage, and write latency if acks wait for copies), availability (costs
   failover complexity), latency near users (costs staleness or cross-region write latency), read
   throughput (costs lag anomalies). $1-(1-a)^n$ assumes independent failures; correlated ones
   (same rack, same bug) are the real limit.

   </details>

2. Sync vs async vs semi-sync replication: which loses data on failover?
   <details><summary>Answer</summary>

   Async acks after the leader's log: fastest, loses the unreplicated window. Semi-sync acks after
   one follower received it: no loss if you promote that follower; + one RTT (p99 6.4 ms here).
   Sync-all waits for the slowest (p99 9.5 ms) and blocks if one is down. MySQL semi-sync falls
   back to async after a timeout: 803 writes lost in a 1 s stall with a 200 ms timeout.

   </details>

3. 5,000 writes/s, the async replica lags 2 s, the leader dies. How many acked writes are lost?
   <details><summary>Answer</summary>

   Write rate × unreplicated window = 5,000 × 2 = **10,000**, unless the old disk is recovered.
   The simulation matches the formula (1,016 lost for 1 s at 1,000 writes/s).

   </details>

4. Why does replication lag sometimes grow without bound?
   <details><summary>Answer</summary>

   A follower is a queue with utilization $\rho$ = write rate × apply cost. Single-threaded apply
   with $\rho \ge 1$ (bulk load, long transaction) grows lag linearly: the slow follower went from
   p99 10.8 ms at 1.0 writes/ms to 1,066 ms at 1.5. Alert on the slope of lag, not only its value.

   </details>

5. Define read-your-writes and give two implementations.
   <details><summary>Answer</summary>

   Users always see their own completed writes. Read from the leader for a window after a write,
   or keep the write's LSN/GTID and read only from replicas that applied it (else the leader).
   Measured 2 ms after a write: 70% stale from random followers, 0% with the token, 37% of those
   reads sent to the leader. Cross-device needs the token in a server-side session.

   </details>

6. Monotonic reads vs consistent prefix, and their fixes?
   <details><summary>Answer</summary>

   Monotonic reads: a user never sees time go backwards; fix with sticky replicas or a max-seen-LSN
   (22% → 0). Consistent prefix: causally related writes in different partitions appear out of
   order (answer before question); fix with one partition/log or dependency tracking (11% → 0).

   </details>

7. Statement-based vs WAL-shipping vs logical row-based replication?
   <details><summary>Answer</summary>

   Statement: compact, but `NOW()`/`RAND()`/auto-increment diverge (50/50 runs in the check). WAL:
   exact, but ties both sides to one storage version. Logical rows: deterministic,
   version-independent, feeds CDC; bigger for bulk updates. Modern default: logical rows.

   </details>

8. Walk through a failover and name four hazards.
   <details><summary>Answer</summary>

   Detect (timeout), choose (most up-to-date follower), reconfigure and fence the old leader.
   Hazards: lost acked writes (async); wrong leader (up to 575 lost in the check); split brain
   (fix: epochs/fencing); reused auto-increment IDs; flapping from short timeouts.

   </details>

9. Why does R + W > N make a read see the latest acked write?
   <details><summary>Answer</summary>

   Any $R$ and $W$ nodes out of $N$ share at least $R + W - N \ge 1$ node (pigeonhole), which has
   the write; versions pick it. Check: R2W2 and R1W3 had 0 stale reads of 300; R1W1 had 74.

   </details>

10. Why is R + W > N still not linearizable?
    <details><summary>Answer</summary>

    Sloppy quorums; a write concurrent with reads lets one reader see new and a later one old (fix:
    ABD read write-back); failed writes are not rolled back; a replica with the new value is rebuilt
    from a stale one; LWW clock skew drops acked writes. Use consensus for linearizability.

    </details>

11. Sloppy quorums and hinted handoff: what and at what cost?
    <details><summary>Answer</summary>

    Down home replicas are replaced by the next healthy ring nodes, which hold the write with a hint
    and hand it off later. Availability at 20% node failure: strict N3W2 0.890, sloppy 1.000. Cost:
    no quorum-overlap guarantee until handoff; hints expire (Cassandra: 3 h by default).

    </details>

12. Read repair vs anti-entropy?
    <details><summary>Answer</summary>

    Read repair fixes replicas a read finds stale: free for hot keys, never for cold ones.
    Anti-entropy compares replicas in the background with Merkle trees and fixes everything, at a
    CPU/disk/network cost, and must finish within the tombstone grace period.

    </details>

13. How does a Merkle tree cut anti-entropy cost, and what does depth trade off?
    <details><summary>Answer</summary>

    Compare roots, descend only into differing subtrees: about $1 + 2dD$ hashes in $D+1$ round
    trips instead of $n$. 50,000 keys, depth 14: one difference costs 29 hashes and 8 keys. Too
    shallow means many keys per leaf (depth 10 shipped 93,926 keys for 3,000 differences, more
    than naive); too deep costs memory and rebuild time.

    </details>

14. What is a tombstone and how do deleted values come back?
    <details><summary>Answer</summary>

    A delete marker. If it is purged (`gc_grace_seconds`, 10 days by default in Cassandra) before
    a replica that missed the delete is repaired, repair copies the old value back. Repair more
    often than the grace period.

    </details>

15. A hot key is written every 1 ms via 5 nodes with up to 2 ms of clock skew. How many writes
    does LWW lose?
    <details><summary>Answer</summary>

    Small-ratio formula $(1-\frac1n)\frac{s}{6G} = 0.8 \times 2/6 \approx 27\%$ (an overestimate
    at $s/G = 2$); the simulation averaged over offset draws gives ~20%. Tens of percent: use a CRDT
    counter or a single writer.

    </details>

16. Lamport vs vector clocks?
    <details><summary>Answer</summary>

    Lamport: one integer, $a \to b \Rightarrow L(a) < L(b)$ only; it ordered 55,178 of 61,382
    concurrent pairs. Vector clocks: $a \to b \Leftrightarrow V(a) < V(b)$, incomparable means
    concurrent; O(processes) per timestamp.

    </details>

17. What is a hybrid logical clock and why do CockroachDB and MongoDB use one?
    <details><summary>Answer</summary>

    $(l, c)$ with $l$ the largest physical time seen and $c$ a tie-breaker: causal like Lamport,
    within the clock skew of real time (18 ms max with 20 ms skew), 64 bits. Good for MVCC
    snapshots and "as of" reads, if skew is bounded (CockroachDB enforces a max offset).

    </details>

18. Siblings and version vectors: how do they work, and what goes wrong with deletes?
    <details><summary>Answer</summary>

    A write with context V dominates V; two writes from the same context are concurrent, so both
    are kept and returned; the client merges and writes with the merged context. Union merges
    resurrect deleted items; use an OR-Set.

    </details>

19. What makes a state-based CRDT, and why does each law matter?
    <details><summary>Answer</summary>

    Merge is commutative (any order), associative (any grouping, gossip relays) and idempotent
    (duplicates harmless). Breaking idempotence (merge = sum) made the counter wrong in 184/200
    runs, by up to 11.8×.

    </details>

20. Can a CRDT enforce "balance never below zero"?
    <details><summary>Answer</summary>

    No: two replicas at 100 each accept −80; both valid locally, merged −60. The invariant is not
    invariant-confluent, so withdrawals need a leader, escrow (pre-split balance) or consensus.
    Deposits can stay coordination-free.

    </details>

21. How does an OR-Set make add win over a concurrent remove?
    <details><summary>Answer</summary>

    Each add gets a unique tag; remove tombstones only the tags it observed. The concurrent add's
    tag was not observed, so it survives the merge. Cost: tag and tombstone metadata.

    </details>

22. OT or CRDT for a Google Docs-like editor?
    <details><summary>Answer</summary>

    OT with a central server needs only TP1 (3,000/3,000 in the check) and small metadata: Google
    Docs. Without a central order it needs TP2, which simple transforms break (47/3,000 diverged).
    Sequence CRDTs converge peer-to-peer and offline, at the cost of per-character ids and
    tombstones. Online and server-centric: OT; offline-first: CRDT.

    </details>

23. N=3, R=1, W=1, no background propagation: P(read misses the write)? Why is reality better?
    <details><summary>Answer</summary>

    $\binom{2}{1}/\binom{3}{1} = 2/3$. The write keeps propagating after the ack: with 1 ms hops
    the read sees it 75.2% of the time immediately and 99.4% after 4 ms; heavy tails stretch it
    (99.0% only after 10 ms).

    </details>

24. After adding a read replica in another region, users say "my changes disappear for a few
    seconds". Diagnose and fix.
    <details><summary>Answer</summary>

    Cross-region async lag breaks read-your-writes and monotonic reads. Confirm lag at complaint
    times. Read from the leader region briefly after a user's write, or carry an LSN token and
    wait/fall back; pin sessions for monotonic reads; show optimistic local state in the UI.

    </details>

25. Design a multi-region active-active shopping cart.
    <details><summary>Answer</summary>

    Partition by cart id, accept writes locally, replicate asynchronously. Model the cart as an
    OR-Map of item → PN-Counter so concurrent adds/removes merge without resurrection. Checkout is
    not a CRDT operation: route it to one home region (or consensus) to reserve stock and charge
    exactly once. SLO: 99% of regions see a change within 1 s.

    </details>

26. Principal: leadership wants "active-active in three regions for every service". Respond.
    <details><summary>Answer</summary>

    Ask which operations need which consistency rung, the RPO/RTO per flow, and the budget. Most
    services fit active-passive or a home region per tenant; multi-writer only for mergeable data.
    Price bandwidth (≈\$2,500/month per 50 MB/s stream at \$0.02/GB) and conflict-handling effort;
    start with one critical flow and game-day the failover.

    </details>

27. Principal: leaderless (Cassandra-style) vs Raft-based SQL for a new core system. How does it
    age over three years?
    <details><summary>Answer</summary>

    Leaderless: write availability and scale, but LWW, no multi-key transactions, and a permanent
    repair/tombstone burden; uniqueness and transactions get bolted on later. Raft-based:
    linearizable ranges and transactions, simpler app code; a majority round trip per write and
    leader hot spots. Default to consensus unless partition-time write availability is a hard
    requirement and the data is append-mostly.

    </details>

## 18. Exercises

1. **Break the counter.** Make `GCounter.merge` in `crdt.py` *add* the other replica's counts
   instead of taking the max. Predict which checks fail, then run the check. (Observed: G-Counter
   and PN-Counter converge in **0/200** runs: merge is no longer idempotent.)
2. **Break RGA.** Delete the `while` loop in `RGA._integrate`. Predict: concurrent inserts land in
   arrival order. (Observed: **16/300** runs converge.) Restore it and flip `>` to `<`: now the
   single-writer specification fails (4/200 scripts match). Explain why.
3. **Break failover.** Make `leader_follower.failover` always promote follower 0. Which check fails,
   and why does semi-sync alone not protect you? (Observed: "semi-sync / sync + promote most
   up-to-date: no acknowledged write lost" fails.)
4. **Dynamo's same-coordinator lost update.** Add a check where two blind writes (no context) to
   one key go through the same coordinator and one silently disappears; fix it with dotted version
   vectors so both survive as siblings.
5. **Delta CRDTs.** Add `GCounter.delta()` (entries changed since the last send) and gossip deltas;
   measure bytes per round vs full state for 1,000 replicas and add a convergence check.
6. **OR-Map cart.** Build an OR-Map of item → PN-Counter and reproduce section 10's resurrected
   item: union-merged siblings bring it back, the OR-Map does not. Add both to the check.
7. **ABD reads.** Make `Cluster.get` write the newest version back to a write quorum before
   returning; construct section 6's "new then old" history, show it disappears, measure latency.
8. **Causal consistency.** Make `consistent_prefix` carry the question's LSN with the answer and
   hide the answer until the question is visible; show 0 violations and measure the delay.
9. **Cross-DC PBS.** Give `pbs_consistency` a two-datacenter latency model (0.5 ms local, 70 ms
   remote); compare a local quorum with a global quorum on staleness and write latency.
10. **Repair scheduling.** Simulate a week of writes where each replica misses 1% of writes and no
    hints exist; find the anti-entropy interval (1 h, 6 h, 24 h) that minimizes traffic while
    keeping divergence below 0.1% of keys.
11. **Design: multi-region user profiles.** 200 M users, 3 regions, 50k reads/s, 2k writes/s,
    unique usernames. Choose the consistency rung per field, replication, failover policy and a
    staleness SLO; estimate cross-region bandwidth cost. One page with [`../principal/`](../principal/)
    templates.
12. **Design: offline-first notes sync.** Compare per-note LWW, per-paragraph LWW and a sequence
    CRDT for notes edited offline for days; estimate CRDT metadata per 10,000 edits and a
    tombstone-compaction policy. One page.

## 19. Resources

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
