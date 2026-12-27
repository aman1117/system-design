# Consensus: how machines agree when anything can fail

This folder builds agreement from scratch: a faithful **Raft** (elections, replication, commit,
snapshots, client sessions, ReadIndex and lease reads) on a simulated network that delays,
drops, duplicates and reorders messages, partitions links and crashes servers; a
**linearizability checker**; a **lease lock with fencing tokens**; and **two-phase commit** with
crashes and recovery. The check fuzzes Raft over 300 seeds of partitions and crashes, tests every
safety property of the paper, then removes one rule at a time and catches each bug. No etcd, no
ZooKeeper client, no library: you see every line.

Consensus is where intuition fails most often: "just elect a leader", "just take a lock", "just
retry the commit" each hide a way to lose acknowledged data. After this module you can say which
rule prevents which failure, what it costs in milliseconds, and when you need none of it.

> **Prerequisite:** [`../replication/`](../replication/) (leaders, quorums, failover hazards,
> clocks), [`../storage_engines/`](../storage_engines/) (WAL and fsync: Raft's log *is* a WAL),
> [`../estimation/`](../estimation/) (latency numbers, tail latency).
>
> **Used by:** [`../interviews/19-job-scheduler.md`](../interviews/19-job-scheduler.md),
> [`../interviews/02-rate-limiter.md`](../interviews/02-rate-limiter.md),
> [`../interviews/12-ride-hailing.md`](../interviews/12-ride-hailing.md),
> [`../interviews/23-stock-exchange.md`](../interviews/23-stock-exchange.md),
> [`../interviews/26-hotel-reservation.md`](../interviews/26-hotel-reservation.md),
> [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md),
> [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md).

<!-- maths -->
> **Maths for this module:** [The pigeonhole principle](https://github.com/aman1117/math/blob/main/counting/README.md#the-pigeonhole-principle) (majorities overlap) · [Total orders](https://github.com/aman1117/math/blob/main/sets_orders/README.md#total-orders) (one order for everybody) · [For all, there exists](https://github.com/aman1117/math/blob/main/logic_proof/README.md#for-all-there-exists) (safety and liveness) · [Proof by contradiction](https://github.com/aman1117/math/blob/main/logic_proof/README.md#proof-by-contradiction) (two leaders are impossible) · [Induction](https://github.com/aman1117/math/blob/main/logic_proof/README.md#induction) (logs that agree) · [The fastest, the slowest, the k-th](https://github.com/aman1117/math/blob/main/distributions/README.md#the-fastest-the-slowest-the-k-th) (commit latency) · [Jitter](https://github.com/aman1117/math/blob/main/randomness/README.md#jitter) (election timeouts). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#consensus).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `raft.hpp`, `raft.cpp` | Raft's Figure 2 rule by rule in `RaftNode`: elections with the **election restriction** (`_log_up_to_date`), `AppendEntries` with conflict truncation and back-up hints, `_advance_commit` with the **current-term rule**, `InstallSnapshot`, a `KVStore` with client sessions, four read paths (`Log`, `ReadIndex`, `Lease`, unsafe `Local`). Plus `Sim`, a faulty `Network`, retrying `Client`s, `Cluster`, `SafetyMonitor`, `fuzz_run`, `figure8_scenario`, `forgotten_vote_scenario`. The program runs a cluster under faults and prints statistics. |
| `linearizability.hpp`, `linearizability.cpp` | Wing & Gong / Knossos-style checker (`check_key`: DFS with memoization on (placed operations, value), per-key decomposition, unanswered ops optional), a brute-force oracle, random histories, five classic anomalies. |
| `lock.hpp`, `lock.cpp` | `LockService` (lease + monotonically increasing fencing token), `Storage` fencing nothing / writes / every access, pausing `Worker`s, `simulate` (lost updates), `gc_pause_story` (Kleppmann's scenario). |
| `two_pc.hpp`, `two_pc.cpp` | 2PC: `Coordinator` (forced commit record, presumed abort, recovery, scripted crash points), `Participant` (forced prepare, blocking, cooperative termination), `run_transaction`, `blocking_demo`, two classic bugs as options. |
| `quorum_latency.hpp`, `quorum_latency.cpp` | Commit latency = RTT to the majority-th closest replica: closed form vs `raft.hpp`, five replica placements over approximate inter-region RTTs. |
| `experiments.hpp`, `experiments.cpp` | The measurements behind figures and tables: elections vs timeout spread, commit latency vs cluster size, throughput vs batching, a partition, a stale read. |
| `consensus_check.cpp` | 25 checks in under a second: Raft safety and liveness over 300 fuzzed runs, linearizable client histories, four Raft negative controls, checker vs brute force, fencing, 2PC atomicity, blocking and two bugs, latency formula vs simulation. |
| `raft_visual.cpp` | Five servers, message by message: election, committed write, partition stranding the leader, new leader, heal and log repair. |
| `make_figures.cpp` → `images/` | The nine figures, from the simulations. |

### Suggested order

1. Read sections 1–2. Run `./run consensus/raft_visual` (Enter through five steps, or
   `--no-pause`) and keep the output open for sections 5–7.
2. Read section 3; run `./run consensus/linearizability`.
3. Read sections 4–7 with `raft.hpp` open (`start_election`, `_on_request_vote`,
   `_on_append_entries`, `_advance_commit`). Run `./run consensus/raft`.
4. Run `./run consensus/consensus_check`: safety over 300 seeds, and each rule's negative control
   failing on cue.
5. Read sections 8–10; run `./run consensus/quorum_latency` and `./run consensus/experiments`.
6. Read sections 11–13; run `./run consensus/lock`.
7. Read sections 14–15; run `./run consensus/two_pc`.
8. Read the case studies, the lens and the tips; answer the questions out loud; do the exercises.

Redraw the pictures with `./run consensus/make_figures`. Run everything from the repo root. `./run`
compiles a program the first time; after that every program here finishes within two seconds. Time
is simulated (ms), so every run prints the same numbers.

---

## 1. Why consensus: one decision, many machines, any of them may fail

**The problem.** Replicate a database on three machines ([`../replication/`](../replication/))
and they must agree on *the order of writes* and *who is primary*. Get it wrong and you get
**split brain**: two primaries accept writes and one side's acknowledged writes are discarded on
reconciliation. "A script promotes the replica when the primary stops answering" cannot tell a
dead primary from a slow network, so eventually it promotes while the old primary is alive.

**Consensus** (crash-recovery model): processes propose values and **agree** (no two decide
differently), with **validity** (the decision was proposed) and **termination** (every correct
process decides). Decide once and you elect a leader. Decide once per log slot and you get a
**replicated log** (atomic / total order broadcast): replicas apply the same commands in the same
order, so deterministic state machines stay identical.

| Use | What is agreed | Real systems |
|---|---|---|
| Leader election | who leads in term $t$ | etcd, ZooKeeper, Chubby, Kafka KRaft |
| Replicated state machine | the order of commands | etcd, Consul, CockroachDB ranges, Spanner groups |
| Locks and leases | who holds a resource, until when | Chubby, ZooKeeper recipes, etcd leases |
| Membership, configuration | which servers and config are live | Kubernetes (etcd), Kafka controllers |
| Atomic commit | commit or abort across shards | Spanner, CockroachDB (2PC over consensus groups) |

```mermaid
flowchart LR
    C["Client"] -->|"put x=1"| L["Leader: consensus module"]
    L --> LOG1["Log: 1 x=1, 2 y=2, 3 x=3"]
    L -->|"AppendEntries"| F1["Follower 1"]
    L -->|"AppendEntries"| F2["Follower 2"]
    F1 --> LOG2["Same log"]
    F2 --> LOG3["Same log"]
    LOG1 --> SM1["State machine: x=3, y=2"]
    LOG2 --> SM2["State machine: x=3, y=2"]
    LOG3 --> SM3["State machine: x=3, y=2"]
```

**Failure model.** Raft, Paxos and Zab assume **crash-recovery, non-Byzantine** faults: servers
stop, restart with their disk, or are slow; the network delays, drops, duplicates and reorders;
nobody lies. They tolerate $f$ failures with $2f + 1$ servers: with $f = 1$, 2 of 3 servers survive,
and 2 is still a majority. Byzantine tolerance (servers may lie) needs $3f + 1$: you can wait for
only $n - f$ answers, because $f$ servers may stay silent, and $f$ of those answers may be lies. The
honest answers must outnumber the lies, so $n - 2f > f$, that is $n > 3f$. It also costs far more
messages; it is for mutually distrusting parties, rarely inside one company. Cloudflare's 2020
incident (section 16) shows that "nobody lies" includes "everyone sees the same network", and that
can break.

**When not to use it.** Every write pays a majority round trip and progress needs a live
majority. Commutative data (CRDTs), single-writer data and idempotent work usually do not need
it (section 15).

## 2. Consistency models, precisely

| Model | Promise | Real-time order? | Example |
|---|---|---|---|
| Eventual | if writes stop, replicas converge | no | DNS, Dynamo-style LWW stores |
| Causal | if A could have influenced B, everyone sees A first | causal only | COPS, MongoDB causal sessions |
| Sequential | one total order, consistent with each client's program order | **no** | ZooKeeper reads from the local server (no `sync`) |
| **Linearizable** | each op takes effect at one instant between invocation and response | **yes** | etcd, Consul `consistent` mode, ZooKeeper writes |
| Serializable | transactions appear in *some* serial order | no | SQL databases at SERIALIZABLE |
| **Strict serializable** | serializable + real-time order | **yes** | Spanner ("external consistency"), FoundationDB |

```mermaid
flowchart BT
    E["Eventual"] --> CA["Causal"]
    CA --> SQ["Sequential"]
    SQ --> LIN["Linearizable: single objects, real time"]
    SER["Serializable: transactions, any order"] --> SS["Strict serializable"]
    LIN --> SS
```

An arrow means "also keeps the promise below it". One detail: causal order alone does not say that the
replicas ever become equal. Real systems promise both, and papers call that *causal+*; the picture
means this version.

**Linearizability** (Herlihy & Wing, 1990) is a recency guarantee: once a write returns, every read
that *starts* later sees it, whichever replica answers. It is **local**: a history is linearizable
if and only if each object's sub-history is, so you reason per key (serializability does not
compose). And it behaves like one copy, which is what locks, leadership and uniqueness checks need:
anything weaker lets two clients both "win". **Sequential** consistency allows a read to miss a
write that finished earlier in real time (you write, phone a friend, they read the old value);
**serializable** lets a transaction that started after T1 committed be ordered before it. **Strict
serializability** forbids both.

**The price.** Attiya & Welch (1994) showed linearizable reads and writes cannot both be fast:
some operations wait on the order of the network delay. Section 10 puts numbers on it.

**When not to use it.** A feed, a view counter or a catalog gains nothing users notice from
linearizability and loses latency and partition availability. Use read-your-writes or causal
guarantees there ([`../replication/`](../replication/)) and keep linearizability for the objects
where two winners would be a bug.

## 3. Checking linearizability: is this history legal?

**The problem.** You cannot unit-test linearizability; the bug needs a particular interleaving
with a partition. Jepsen made the method standard: run real clients against a cluster while
injecting faults, record each operation as `[invoke, response]` with its result, and ask whether
*some* instant inside each interval explains every result.

**The algorithm** (Wing & Gong 1993, memoized as in Lowe 2017, Knossos and Porcupine): pick an
operation that may go next (no other pending operation *finished* before it *started*), apply it to
a sequential register, recurse, backtrack on a wrong result:

```cpp
// linearizability.hpp, check_key (abridged)
const std::function<bool(const Value&)> search = [&](const Value& state) {
    if (left == 0) return true;                            // every answered operation has its place
    if (!seen.insert({done, state}).second) return false;  // been here before: the same future
    const double limit = detail::horizon(ops, done);       // the earliest response among those not done
    for (std::size_t i = 0; i < ops.size(); ++i) {
        if (ops[i].invoke > limit) break;  // someone else finished before this operation started
        if (done[i]) continue;
        const auto [fits, next] = step(state, ops[i]);
        if (!fits) continue;
        const int answered = ops[i].response.has_value();
        done[i] = true, left -= answered;
        if (search(next)) return true;
        done[i] = false, left += answered;  // backtrack
    }
    return false;
};
```

`done[i]` says that operation `i` already has its place, `left` counts the answered operations that
still need one, and `state` is what the register holds now.

- **Memoization** on (placed operations, value): different orders reaching the same set and value
  have the same future. The 14,462 client operations run through Raft in the check needed at most
  **130** states per run (both keys together).
- **Per key** (P-compositionality, Horn & Kroening 2015), since linearizability is local.
- **Indeterminate ops.** A timed-out write may or may not have happened: its response time is
  $+\infty$, so it can be placed anywhere after its invocation or nowhere. Treating a timeout as
  "failed" is the classic bug in checkers and in retry logic.

The general problem is NP-complete (Gibbons & Korach, 1997): no known algorithm is fast on every
history, because $n$ overlapping operations can have up to $n!$ orders ($10!$ is 3.6 million). Real
histories overlap little, so the search stays small. The check validates the checker against the
definition: `brute_force` tries every subset of unanswered ops and every real-time
respecting order; on 1,500 random histories (925 linearizable, 575 not) they agree **1500/1500**,
and the five classic anomalies are rejected with the op that cannot be placed:

```
rejected  two CAS from the same value both succeed
    key x: no valid next operation among: C cas(x, 0->2) = True [2, 5]
```

![A non-linearizable history from unsafe leader reads](images/stale_read.svg)

**What to look at:** a history from the fuzz with the unsafe `ReadMode::Local` (a leader answers
reads from its own state without checking it is still leader). Client c3 reads **6** at
1,043–1,059 ms, then its next read (1,069–1,137 ms) returns **4**. Instrumenting the run shows why:
S3, leader of term 3 since 938 ms, answered the first read; its reply to the next request was
lost, c3 retried on S1, the term-2 leader still cut off by a partition and unaware it was
replaced, and S1 answered from stale state. No choice of points explains "6 then 4" for
non-overlapping reads. With log, ReadIndex or lease reads the 300-seed fuzz has no violation.

**When not to use it.** A checker judges a history, not the system: coverage comes from the fault
injection (partitions, pauses, clock skew), not from the checker.

## 4. CAP, PACELC, FLP and quorums

**CAP** (Brewer, PODC 2000 keynote; proved by Gilbert & Lynch, 2002): with partitions possible, a
system cannot be both **linearizable** and **available** (every request to a non-failed node gets a
non-error answer). Partitions happen, so the choice is what to do *during* one: refuse some
requests (CP: Raft's minority side) or serve possibly stale data and reconcile (AP: Dynamo).
"Pick two" is wrong (there is no CA distributed system), and a CP system is still *highly*
available: the majority side keeps working. **PACELC** (Abadi, 2012) adds the normal case: *else*,
trade latency against consistency. Raft is PC/EC: a majority round trip on every write.

![Throughput on each side of a partition](images/partition_availability.svg)

**What to look at:** `partition_timeline` (`experiments.hpp`), 5 servers, 4 clients writing flat
out. At 1.0 s the leader S1 and one follower are cut off with two clients. The minority side drops
to **0** writes/s for the whole partition: S1 still thinks it leads and appends, but can never reach
3 of 5. The majority side stalls only for an election timeout: S4 wins **term 3, 200 ms after the
cut**, then runs at about 120 writes/s (130 before). After the heal S1 sees term 3, steps down, and
its clients follow the redirect. CP in practice: unavailable for a minority, never inconsistent.

**FLP** (Fischer, Lynch & Paterson, 1985): in an asynchronous system no deterministic protocol
guarantees consensus terminates if one process may crash, because a crashed process looks like a
slow one. Practical protocols keep **safety always and liveness when the network behaves** (partial
synchrony, Dwork, Lynch & Stockmeyer 1988), with randomization to break symmetry. You can watch FLP
in section 5: with identical timeouts, 139 of 200 elections had no leader after 10 s, and nothing
wrong was ever decided.

**Quorums.** A majority of $n$ is $\lfloor n/2 \rfloor + 1$ (half, rounded down, plus one). Any two
majorities share a server: in a cluster of 5, two groups of 3 would need $3 + 3 = 6$ servers. That
fact carries every safety proof here. $n = 3$ tolerates 1 failure, $n = 5$ tolerates 2; even sizes
add a server without adding tolerance (4 still tolerates 1, with a bigger quorum).

How often is a quorum lost? Say each server is down 1% of the time, independently. Three servers
lose their quorum when two or three are down. There are 3 ways to pick the two that are down; each
has probability 0.01 × 0.01 × 0.99 (the third is up). All three are down with probability $0.01^3$:

```math
3 \times 0.01^2 \times 0.99 + 0.01^3 \approx 3.0 \times 10^{-4}
```

A year has 8,760 hours, so that is about 2.6 hours per year. Five servers lose it when three, four
or five are down. $\binom{5}{3} = 10$ is the number of ways to pick 3 servers out of 5, and
$\binom{5}{4} = 5$ the number of ways to pick 4:

```math
\binom{5}{3} \times 0.01^3 \times 0.99^2 + \binom{5}{4} \times 0.01^4 \times 0.99 + 0.01^5 \approx 9.9 \times 10^{-6}
```

That is about 5 minutes per year. Correlated failures (a rack, a zone, a bad deploy) dominate in
reality, so placement across failure domains matters more than $n$.

**When not to use it.** Majorities are not the only safe quorums: Flexible Paxos (Howard et al.,
2016) shows only election and replication quorums must intersect. Most systems keep plain
majorities because they are easy to reason about.

## 5. Raft I: terms and leader election

**The problem.** A replicated log is easy with a leader that never fails. The hard part is
replacing it: the new leader must be unique and must not lose anything committed. Raft (Ongaro &
Ousterhout, USENIX ATC 2014) answers with a **strong leader** (entries flow only leader →
followers), **terms** as a logical clock, and **randomized election timeouts**.

**Terms.** Each term starts with an election and has at most one leader. Every message carries the
sender's term; a server that sees a higher term adopts it and becomes a follower (`_step_down`),
and requests with a lower term are rejected. A deposed leader learns it was replaced the moment it
talks to anyone in the new term.

```mermaid
stateDiagram-v2
    [*] --> Follower
    Follower --> Candidate: election timeout, no heartbeat
    Candidate --> Candidate: split vote, new term
    Candidate --> Leader: votes from a majority
    Candidate --> Follower: sees current leader or higher term
    Leader --> Follower: sees a higher term
```

```cpp
// raft.hpp, RaftNode (abridged)
void start_election() {
    state = State::Candidate;
    ++current_term;
    voted_for = id;
    votes_ = {id};
    _reset_election_timer();
    for (const std::string& p : peers) net.send(id, p, RequestVote{current_term, id, last_index(), last_term()});
}
// _on_request_vote grants iff: same term, not yet voted for someone else, _log_up_to_date(m)
```

One vote per server per term plus quorum intersection gives **Election Safety** (at most one
leader per term); `_log_up_to_date` is the election restriction of section 7. Step 1 of
`raft_visual.cpp` (timeouts 150–300 ms, one-way delays 2–8 ms):

```
t=  186.6 ms     S5 → S3    RequestVote(term 1, last log 0@t0)
t=  191.1 ms     S4 → S5    vote GRANTED (term 1)
t=  192.0 ms     S1 → S5    vote GRANTED (term 1)       <- 3 of 5: S5 is leader
t=  196.3 ms     S5 → S4    AppendEntries(term 1, prev 0@t0, [no-op], commit 0)
```

**Why randomize.** Candidates that start together split the vote, time out together and split again:
FLP's livelock. `election_trial` (`experiments.hpp`) crashes a steady leader and times the new
election (200 trials per row, 5 servers, one-way delay 1–5 ms). A trial without a leader after 10 s
counts as "> 10 s"; leaving such trials out would make the worst setting look good:

| Election timeout (ms) | Median down time | p99 | Mean terms | > 1 term needed | No leader after 10 s |
|---|---|---|---|---|---|
| 150–150 | > 10 s (446 ms for the 61 that finished) | > 10 s | 47.8 | 88% | **139 / 200** |
| 150–151 | 2,384 ms (1,782 ms for the 173 that finished) | > 10 s | 24.5 | 90% | 27 |
| 150–155 | 300 ms | 2,250 ms | 3.3 | 71% | 0 |
| 150–175 | 144 ms | 455 ms | 1.15 | 12% | 0 |
| 150–300 | 159 ms | 425 ms | 1.03 | 3% | 0 |
| 12–24 | 23 ms | 91 ms | 1.56 | 38% | 0 |

"Mean terms" and "> 1 term needed" are linked. Say every term fails with the same probability $p$,
whatever happened before. Term 1 always runs, term 2 runs with probability $p$, term 3 with
probability $p^2$, and so on, so the mean number of terms is $1 + p + p^2 + \dots = 1/(1 - p)$. For
$p = 0.71$ that gives 3.4 (measured: 3.3), for $p = 0.38$ it gives 1.6 (measured: 1.56). The first
two rows need far more terms than this rule says (47.8, not 8.3): with almost no randomness every
round repeats the timing of the last one, so an election that failed once keeps failing.

![Election time vs timeout randomization](images/election_cdf.svg)

**What to look at:** left, a fixed 150 ms minimum with growing spread. No spread (blue): most trials
never elect a leader within 10 s; 1 ms is still terrible; 5 ms brings the median to 300 ms; from 25
ms on almost every election finishes in one round, about 150 ms after the crash. The Raft paper's
Figure 16 (extended version; "time to detect and replace a crashed leader") has the same shape on
real servers: with 150–150 ms elections "consistently took longer than 10 seconds", 5 ms of spread
gave a median of 287 ms (here: 300 ms), and 50 ms of spread a worst case of 513 ms over 1,000
trials. Right: shrinking the whole range speeds failover (12–24 ms: median 23 ms) until the timeout
nears the round trip and split votes return (38% need another term at 12–24 ms, 3% at 150–300 ms).

![Split votes vs timeout spread](images/split_votes.svg)

**What to look at:** elections needing more than one term fall from about 90% with 0–2 ms of spread
to **37% at 10 ms, 12% at 25 ms, 2–3% at 100–150 ms**; with no spread an election uses about 48
terms on average (unfinished ones are counted up to the 10 s limit). Make the spread several one-way
delays, so the first candidate's RequestVotes land before anyone else times out.

**Timing rule** (paper): broadcast time ≪ election timeout ≪ MTBF, where ≪ means "much smaller" (at
least about ten times) and MTBF is the mean time between failures of a server. With RPC + fsync at
0.5–20 ms and server MTBF in months, timeouts are hundreds of ms to seconds; etcd defaults to a 100
ms heartbeat and a 1,000 ms election timeout, raised across regions.

**Trade-offs.** Short timeouts mean faster failover but more spurious elections. **PreVote** (a
candidate first asks "would you vote for me?" without raising its term, so a returning partitioned
server does not depose a healthy leader) and **CheckQuorum** (a leader that has not heard from a
majority steps down) limit disruption; etcd implements both, this module leaves them to exercise 6.

**When not to use it.** If any one process may do periodic work and doing it twice is harmless, a
lease row in an existing database (section 13) is simpler than an election.

## 6. Raft II: log replication and commit

**The problem.** Make every follower's log equal the leader's over a network that drops,
duplicates and reorders, and decide when an entry is safe to apply and acknowledge.

**AppendEntries** carries entries plus the index and term just before them (`prev_index`,
`prev_term`); a follower accepts only if its entry there matches. This gives **Log Matching**: same
index and term implies identical logs up to that index. The proof is by induction. A leader creates
one entry per index and term, so the entries themselves are equal. Empty logs match; and if two logs
match up to entry $i$, and entry $i + 1$ is accepted only when entry $i$ matches, then they match up
to entry $i + 1$ too. On a mismatch the leader backs `next_index` up; the follower's `hint` skips a
whole conflicting term per round trip.

```cpp
// raft.hpp, RaftNode::_on_append_entries (after the term and consistency checks)
i64 index = m.prev_index;
for (const Entry& e : m.entries) {
    ++index;
    if (index <= snap_index) continue;  // already compacted into the snapshot (and so committed)
    if (index <= last_index()) {
        if (term_at(index) == e.term) continue;
        monitor_.on_truncate(*this, index);
        log.erase(log.begin() + (index - snap_index - 1), log.end());
    }
    log.push_back(e);
}
const i64 last_new = m.prev_index + std::ssize(m.entries);
if (m.leader_commit > commit_index) _set_commit(std::min(m.leader_commit, last_new));
```

The `continue` on matching entries is essential: truncating unconditionally lets a delayed
duplicate AppendEntries chop off entries the follower already acknowledged, which the leader may
have counted toward a commit. The fuzz duplicates 2% of messages and delays 3% by 50–200 ms to hit
exactly this.

**Commit.** An entry is **committed** once stored on a majority (the leader counts itself); the
leader applies it and answers. Followers learn the commit index from the next AppendEntries.

```mermaid
sequenceDiagram
    participant C as Client
    participant L as Leader S5
    participant A as Follower S2
    participant B as Follower S3
    C->>L: put x=1
    L->>L: append at index 2, term 1
    L->>A: AppendEntries prev 1 at t1, entries x=1, commit 1
    L->>B: AppendEntries prev 1 at t1, entries x=1, commit 1
    A-->>L: ok, match 2
    B-->>L: ok, match 2
    L->>L: 3 of 5 store index 2, commit and apply
    L-->>C: OK
    L->>A: next heartbeat carries commit 2, followers apply
```

From `raft_visual.cpp` step 2: the client's request reaches S5 at 216.5 ms, S2 acks at 220.8, S3
at **224.1 ms (3 of 5: committed)**, and the client has its answer at 231.4 ms. The write waited
for the *second-fastest* follower, not all four. S4 and S1 got the entry 6 ms late because a
heartbeat to them was in flight and this implementation keeps one RPC outstanding per follower;
production libraries **pipeline** and **batch** (section 10).

**When not to use it.** One Raft group serializes every write through one machine's CPU, disk and
NIC. Bigger systems run many groups (multi-Raft: CockroachDB, TiKV) and pay for cross-group
transactions (section 14).

## 7. Raft III: safety, the election restriction and Figure 8

**The problem.** "Committed" must mean "never lost", even if the leader dies right after
answering. Two rules guarantee it; the check removes each.

**Rule 1, the election restriction.** Vote only for a candidate whose log is at least as
up-to-date: last term first, then length.

```cpp
// raft.hpp, RaftNode (abridged: the real one can switch the rule off for the negative control)
bool _log_up_to_date(const RequestVote& m) const {
    return std::pair(m.last_log_term, m.last_log_index) >= std::pair(last_term(), last_index());
}
```

(Pairs are compared by their first number, and by the second only on a tie.)

**Leader Completeness**, sketched: a committed entry sits on a majority $M$; a winner needs votes
from a majority $V$; $M \cap V \ne \emptyset$ (some server is in both groups, section 4). That voter
has the entry, and it votes only for a log at least as up-to-date as its own, which (with rule 2)
contains the entry too; question 9 has the full argument. So entries never flow from followers to
leaders. Without the rule, **51 of 100** fuzz runs break safety, e.g.
`Leader Completeness: S1 (term 4) lacks committed index 2`.

**Rule 2, count replicas only for current-term entries.** A new leader may find an *older-term*
entry on a majority and still must not call it committed:

```cpp
// raft.hpp, RaftNode
void _advance_commit() {
    std::vector<i64> matches = {persisted_};
    for (const auto& [p, f] : followers) matches.push_back(f.match_index);
    std::sort(matches.rbegin(), matches.rend());  // largest first
    const i64 n = matches[majority - 1];          // the highest index stored on a majority
    if (n <= commit_index) return;
    if (cfg.commit_only_current_term && term_at(n) != current_term)
        return;  // Figure 8: never commit an older term's entry by counting replicas
    _set_commit(n);
}
```

Example: five servers store the log up to index 9, 7, 7, 4 and 2. The third largest number is 7, so
three servers (a majority) store entry 7, and only one stores entry 8.

`figure8_scenario` scripts the paper's Figure 8 on five servers: (1) S1 leads and replicates X at
index 2 to S2 only; (2) S1 crashes, S5 wins with S3 and S4 and appends Y at index 2 locally, then
crashes; (3) S1 restarts, wins a later term and copies X to S3 and S4: an older-term entry on 4 of
5 servers; (4) S1 crashes, S5 restarts and wins, because Y's term is newer than X's, and overwrites
X everywhere. Counting replicas in step 3 would have committed X and lost it in step 4:

```
OK   Figure 8: committing an old-term entry by counting replicas loses it  (correct rule:
     0 violations; broken rule: 6, incl. 'State Machine Safety: index 2 applied as two
     different commands (S5)')
```

With the rule, X commits only *indirectly*, under an entry of the leader's own term (which would
also have stopped S5 winning). Hence the **no-op** a new leader appends (`noop_on_elect`): it
commits all earlier entries within one round trip, and section 9 needs it for reads.

**The fuzz.** 300 seeds: 3 or 5 servers; every 60–400 ms a random fault (split into two random
groups, isolate the leader, heal, crash, restart); 0%, 2% or 10% message loss; 2% duplicates; 3%
stragglers; snapshots on half the runs; three retrying clients; then heal and check liveness.
Totals: **708 partitions, 399 crashes, 21,850 of 217,708 messages lost, 3,011 duplicated, 207
snapshots installed, 1,290 terms, 13,056 committed entries, zero violations** of Election Safety,
Log Matching, Leader Completeness and State Machine Safety. All 300 runs converge to identical
state machines, and after healing a leader commits within **477 ms** in the worst run.

Zero violations in 300 runs is evidence, not proof. If a run broke safety with probability $p$, then
300 clean runs in a row would have probability $(1 - p)^{300}$; at $p = 0.01$ that is only 4.9%. So
with 95% confidence $p$ is below 1%. This is the *rule of three*: 0 failures in $N$ runs means
$p < 3/N$. More runs buy more certainty: `./run consensus/consensus_check --seeds 30000` (about 10
s) is clean too, which pushes $p$ below 0.01%.

**When not to use it.** A fuzzer finds what its fault model expresses. Production teams add model
checking (TLA+ specs exist for Raft and most commercial protocols) and long Jepsen-style runs for
what fuzzing misses: membership changes, disk corruption, clock jumps.

## 8. Raft IV: crashes, clients, snapshots and membership

**On disk before replying:** `current_term`, `voted_for` and the log. Drop `voted_for` and
`forgotten_vote_scenario` has S3 vote for S1, crash, restart and vote for S2 in the same term:
`Election Safety: S1 and S2 both lead term 1`. Forget the term and a deposed leader's messages are
accepted; lose acknowledged entries and a counted majority evaporates. Each is an fsync on the
critical path; real systems batch them (section 10) and never turn them off.

**Exactly-once over retries.** A timed-out client retries, maybe on another server, so a command
could run twice. Raft's sessions (dissertation section 6.3): clients number requests and the state
machine keeps the last number and result per client:

```cpp
// raft.hpp, KVStore::apply
const auto last = sessions.find(command->client);
if (last != sessions.end() && command->seq <= last->second.seq)  // duplicate: answer from the session
    return command->seq == last->second.seq ? last->second.result : Value{};
```

Sessions are replicated state (they survive fail-over and go into snapshots) and must expire on
log-entry timestamps, not local clocks. APIs call the same idea an idempotency key
([`../api_design/`](../api_design/)).

**Snapshots.** Servers snapshot the state machine at `last_applied` and drop the log prefix; a
follower behind the snapshot gets **InstallSnapshot** (paper Figure 13). `_on_install_snapshot`
keeps the log suffix if it already matches, ignores stale snapshots, and restarts rebuild the state
machine from the snapshot and replay the log; the fuzz installs 207 snapshots.

**Membership changes.** Switching configs server by server can create two disjoint majorities:
growing {1,2,3} to {1..5}, servers 1–2 on the old config (majority 2 of 3) and 3–5 on the new
(3 of 5) could elect two leaders in one term. **Joint consensus** (paper section 6) uses a
transitional config needing majorities of both. **Single-server changes** (dissertation) add or
remove one server at a time, so old and new majorities always overlap: from 3 to 4 servers they are
2 and 3, and $2 + 3 = 5 > 4$, so they share a server. (From 3 to 5 at once they are 2 and 3 as well,
and 5 servers have room for both.) A subtle bug in the original description surfaced in 2015 (fix: a
new leader commits an entry of its term before changing membership). Production adds **learners /
non-voters** that catch up before they vote.

**When not to use it.** Snapshots and membership are where most Raft implementations had bugs. Use
a mature library (etcd's raft, hashicorp/raft, Apache Ratis) unless building one is the product.

## 9. Linearizable reads: log, ReadIndex and leases

**The problem.** A leader may be deposed without knowing it (section 3). Local leader reads fail
the checker in **7 of 100** fuzz runs.

| Read path | How | Cost | Assumption | Used by |
|---|---|---|---|---|
| Through the log | the read is a log entry | replication + fsync | none | simple systems |
| **ReadIndex** | note `commit_index`, confirm leadership with a heartbeat round acked by a majority, wait until applied | one heartbeat round, no disk | none | etcd's default |
| **Lease** | answer locally while a lease from the last majority-acked heartbeat holds | none | bounded clock drift; voters refuse to elect during the lease | etcd raft option, CockroachDB leaseholders, Spanner leaders |
| Follower ReadIndex | follower gets the read index from the leader, waits to apply it | one RTT | none | etcd followers, TiKV |
| Stale | any replica | none | staleness is fine | etcd serializable reads, CockroachDB follower reads |

```cpp
// raft.hpp, RaftNode::_read (abridged)
if (!_committed_in_term()) return net.send(id, src, ClientReply{c.seq, false, {}, id});  // retry shortly
if (cfg.read_mode == ReadMode::Lease && _lease_valid()) return answer();
pending_reads_.push_back({commit_index, round_ + 1, src, c});  // ReadIndex
_broadcast();
```

`_committed_in_term` matters: a new leader does not know the commit index until its no-op commits. A
**lease** starts when the leader *sent* a heartbeat a majority then acked, and lasts 0.9 × the
minimum election timeout. It only means something if nobody else can be elected meanwhile, so in
lease mode servers ignore RequestVote within a minimum election timeout of hearing from a leader,
and a restarted server waits that long before voting (`_on_request_vote`, `restart`). Leases need
bounded *drift*, not synchronized clocks: 200 ppm over 1,000 ms is 0.2 ms. The dangerous direction
is a leader clock running **slow** (or followers' running fast): the leader's lease then outlives
the followers' refusal window. The factor 0.9 is the safety margin: the followers' clocks may run up
to $1/0.9 \approx 1.11$ times as fast as the leader's (11% fast, or the leader 10% slow). A paused
VM or a clock *jump* breaks leases, which is why etcd keeps ReadIndex as its default. In the fuzz, a
third of the seeds use ReadIndex and a third leases: zero violations.

**Beyond the leader.** *Quorum leases* (Moraru, Andersen & Kaminsky, SoCC 2014) give read leases
on an object to a chosen subset of replicas, so a reader near any of them reads locally; the price
is that every write to that object must reach all current lease holders before it commits. That is
the general shape of fast local reads: whoever reads locally must be on the write path, or must
wait out a lease.

**When not to use it.** Most reads tolerate bounded staleness (dashboards, caches, UIs): serve them
from followers or caches and keep linearizable reads for uniqueness checks and "did it commit".

## 10. The cost of consensus: latency, throughput, geography

**Latency.** The leader writes an entry to its own disk and sends it to all followers in parallel.
The write commits when $m = \lfloor n/2 \rfloor + 1$ of the $n$ servers have it on disk. Say 5
servers, so $m = 3$. The leader's disk needs 2 ms, and the followers answer after 8, 11, 14 and 30
ms. In order: 2, 8, **11**, 14, 30. The third is 11 ms, and that is the commit latency; the 30 ms
follower never matters. In general the leader $L$ is ready after its fsync, and follower $f$ after a
round trip plus its own fsync:

```math
\text{commit latency} = m\text{-th smallest of } \{\text{fsync}_L\} \cup \{\text{RTT}(L, f) + \text{fsync}_f \text{ for every follower } f\}
```

($\cup$ puts the two lists together.) If all disks are equally fast, the leader is the first of the
$m$, so the commit waits for the $(m-1)$-th fastest follower. If the leader's disk is the slow one,
the commit does not wait for it: the followers can be a majority on their own.

```cpp
// quorum_latency.hpp: replicas[0] is the leader, the rest are its followers
inline double commit_latency(const Names& replicas, double fsync = 0, std::optional<double> leader_fsync = {}) {
    std::vector<double> ready = {leader_fsync.value_or(fsync)};  // when each server has the entry on disk
    for (std::size_t i = 1; i < replicas.size(); ++i) ready.push_back(rtt(replicas[0], replicas[i]) + fsync);
    std::sort(ready.begin(), ready.end());
    const std::size_t majority = replicas.size() / 2 + 1;
    return ready[majority - 1];
}
```

The check runs one write through `raft.hpp` for every placement and leader (38 cases, fsync 0 and 2
ms) and matches this formula to within $1.8 \times 10^{-13}$ ms. It also matches in 19 more cases
where the leader's fsync takes 500 ms. Clients pay one more round trip to reach the leader.

**Cluster size.** With random link delays the commit waits for the $k$-th fastest of several random
times; statisticians call that an *order statistic*. `commit_latencies` (`experiments.hpp`) draws
*lognormal* delays: their logarithm follows a bell curve, so they are never negative and sometimes
much longer than usual. The median RTT is about 10 ms. The table compares Raft with waiting for
*all* followers under the same delays:

| Servers | Raft p50 | Raft p99 | Raft p50, spaced writes | Raft p99, spaced writes | Wait-for-all p50 | Wait-for-all p99 |
|---|---|---|---|---|---|---|
| 3 | 9.94 ms | 18.85 ms | 8.79 ms | 17.18 ms | 12.90 ms | 27.44 ms |
| 5 | 11.52 ms | 19.34 ms | 9.63 ms | 15.41 ms | 15.34 ms | 29.80 ms |
| 9 | 12.15 ms | 16.85 ms | 10.06 ms | 14.47 ms | 17.57 ms | 32.22 ms |

The first two columns come from 300 writes sent back to back. They include a small queue: the leader
keeps one RPC in flight per follower, so a follower that is still busy with the last write gets the
next one late. The "spaced" columns (3,000 writes, 100 ms apart) have no queue: they are the pure
order statistic, like wait-for-all.

![Commit latency vs cluster size](images/commit_latency.svg)

**What to look at:** the majority's median creeps up (9.9 → 12.2 ms from 3 to 9 servers: the 1st of
2 replies, then the 4th of 8) while its **p99 drops** (18.9 → 16.8 ms, and 17.2 → 14.5 ms with
spaced writes): one slow replica cannot hold back a majority. The p99 of 300 writes is the third
slowest of them, so it moves by about 1 ms from seed to seed: that is why the blue dashed line first
goes up; the 3,000 spaced writes fall at every step. Waiting for everyone is worse and its tail
grows (27.4 → 32.2 ms). Majority quorums are a tail-latency tool, like hedged requests in
[`../estimation/`](../estimation/). What grows with size is the leader's fan-out.

**Throughput and batching.** With one RPC in flight per follower, the leader commits one entry per
RTT + fsync. Batching $B$ entries per RPC and per fsync multiplies that by $B$ until the leader's
uplink saturates (it sends each entry $n - 1$ times):

```math
\text{throughput} \le \min\left(\frac{B}{\text{RTT} + \text{fsync}},\ \frac{\text{uplink bandwidth}}{\text{entry size} \times (n-1)}\right)
```

![Throughput vs batch size](images/throughput_batch.svg)

**What to look at:** `drain_throughput` (`experiments.hpp`) with RTT 0.5 ms, fsync 1 ms, 100-byte
entries and a 1 Gb/s (125,000 bytes/ms) leader uplink. Batch 1 gives one commit per 1.5 ms, that is
667 per second, at any size (the run measures 666). Then throughput grows almost as fast as the
batch: from batch 16 to 256 (16×) it goes from 10,432/s to 143,755/s (13.8×). The uplink sets the
cap: $125{,}000/(100 \times 2) = 625$ entries per ms (625k/s) for 3 servers, and
$125{,}000/(100 \times 6) \approx 208$ per ms (208k/s) for 7. The formula is an upper bound. It is
close when one limit is far below the other. Near the batch size where they meet it is too high,
because a batch needs both times: first it is sent, then it travels and is forced to disk. At batch
1,024 with 3 servers the formula says 625,000/s and the run gives 427,520/s. At batch 4,096 the
simulation measures 626,226/s and 211,985/s, a little *above* the cap, because the clock stops when
a majority has the last batch, before all copies are sent; with a 4× longer backlog it is 625,237/s
and 209,211/s.

Real systems batch adaptively (group commit: whatever queued during the last fsync goes in the
next), so batching costs no latency at low load; pipelining removes the RTT term; neither moves the
bandwidth cap. Past it you shard into more groups.

**Geography.** Light in fiber covers about 200 km/ms: about 1 ms of RTT per 100 km of path, plus
detours. `quorum_latency.hpp` uses illustrative round numbers (zones 1 ms, US east–central 25,
east–west 65, US east–Europe 80, US east–Tokyo 160, Europe–Tokyo 220 ms) plus 0.5 ms fsync:

| Placement | Best leader | Commit, best leader | Commit, worst leader | Farthest client |
|---|---|---|---|---|
| 3 zones, 1 region | us-east-b | 1.5 ms | 1.5 ms | 2.5 ms |
| 5: 3 zones + 2 regions | us-east-b | 1.5 ms | 81.5 ms | 82.5 ms |
| 3 US regions | us-central | 25.5 ms | 40.5 ms | 65.5 ms |
| 3 continents | us-east | 80.5 ms | 160.5 ms | 240.5 ms |
| 5 regions, global | us-central | 40.5 ms | 130.5 ms | 170.5 ms |

When two leaders commit equally fast, the table shows the one that is closer to its farthest client.
On three continents Europe also commits in 80.5 ms, but then the client in Tokyo waits
$80.5 + 220 = 300.5$ ms instead of $80.5 + 160 = 240.5$ ms.

![Cross-region commit latency](images/geo_latency.svg)

**What to look at:** (1) leader placement matters as much as replica placement: on three continents
Europe or US east (80 ms from each other) commits in 80.5 ms, Tokyo in 160.5 ms, so systems pin
leaders near writers (CockroachDB lease preferences, Spanner's default leader region). (2) Five
global regions beat three continents (40.5 vs 80.5 ms): the leader needs only its two nearest. (3)
"3 zones + 2 regions" commits in 1.5 ms because the majority is local, but then losing that region
loses the majority: **you trade region survival for latency**, and no placement gives both.

**When not to use it.** A global quorum on every write is the wrong default when one region owns the
data. Partition by home region (regional quorums) and keep a global group for the small global state.

## 11. Paxos, Multi-Paxos and the family

**Basic Paxos** (Lamport, 1998; "Paxos Made Simple", 2001) decides one value. Phase 1: a proposer
sends *prepare(b)*; acceptors promise to ignore lower ballots and report values they accepted.
Phase 2: *accept(b, v)* with the highest-ballot reported value (or its own); chosen when a majority
accepts. **Multi-Paxos** runs phase 1 once for all future slots, then streams phase 2: a stable
leader, like Raft.

| Raft | Multi-Paxos | Difference |
|---|---|---|
| term | ballot | same role |
| RequestVote | phase 1 for all slots | Raft elects only up-to-date logs; Paxos lets any proposer win and learn missing values from promises |
| AppendEntries | phase 2 | Raft keeps logs contiguous; Paxos slots can be chosen out of order |
| no-op on election | filling holes with no-ops | same trick, same reason |

Relatives: **Viewstamped Replication** (1988), **Zab** (ZooKeeper), **EPaxos** (SOSP 2013:
leaderless, one round trip for commuting commands), **Flexible Paxos** (2016). Howard & Mortier
(PaPoC 2020) find Paxos and Raft differ mainly in leader election. Interview line: "Raft is
Multi-Paxos with a stricter election rule that keeps logs contiguous and moves data only from
leader to followers."

**When not to use it.** Leaderless protocols win on wide-area latency but are notoriously hard to get
right; pick a leader-based protocol unless the leader's distance is your measured bottleneck.

## 12. Coordination services: Chubby, ZooKeeper, etcd

**The problem.** Every service needs a leader, a lock or shared config; few teams should implement
consensus. Since Chubby (OSDI 2006): run it once, in a small boring cluster, behind simple
primitives.

| Primitive | ZooKeeper | etcd | Used for |
|---|---|---|---|
| data | znodes in a tree | keys with a global increasing **revision** | config, metadata |
| liveness | **sessions**; ephemeral znodes vanish on expiry | **leases** (TTL + keepalive); attached keys vanish | "this process is alive" |
| ordering | **sequential** znodes, zxid | create/mod revision | elections, queues, fencing tokens |
| notification | **watches** (one-shot; persistent since 3.6) | **watch** streams from a revision | caches, controllers |
| atomic update | versioned `setData`, `multi` | `Txn` (compare, then put/delete) | compare-and-set, locks |

**Leader election recipe.** ZooKeeper: create an *ephemeral sequential* node under `/election`;
lowest wins; each other candidate watches only its predecessor (no thundering herd). etcd: a key on
your lease; lowest create revision wins (`concurrency.Election`). **The sequence number or revision
is your fencing token** (section 13); losing the session or lease means stop acting as leader now.

**Guarantees and sizing.** ZooKeeper writes are linearizable with FIFO client order, but reads come
from the connected server and can be stale (`sync` first if needed). etcd reads are linearizable by
default (ReadIndex). Use 3 or 5 servers and small values: etcd caps requests at 1.5 MiB by default
and its storage quota defaults to 2 GiB (8 GiB suggested maximum). It is not a database.

**When not to use it.** Not for high-volume or per-request data, and not as everyone's shared
dependency without isolation: Roblox's 73-hour outage (section 16) centred on one Consul cluster.

## 13. Leases, locks and fencing tokens

**The problem.** A distributed lock must expire, so it is a **lease** (Gray & Cheriton, SOSP 1989).
But a holder can stop longer than its lease without knowing (GC, VM migration, a long fsync) and
then act while someone else holds the lock. `lock.hpp` scripts Kleppmann's scenario (2016):

```
t=   0 ms  client1 acquires the lock: token 33, lease until t=1000
t=  10 ms  client1 reads counter = 0, then a 1,500 ms GC pause starts
t=1000 ms  lease expired; client2 acquires the lock: token 34
t=1010 ms  client2 reads 0, writes 1 with token 34: accepted
t=1510 ms  client1 wakes up, still 'holds' the lock, writes 1 with token 33: ACCEPTED
           final counter = 1, acknowledged increments = 2 -> one acknowledged update LOST
```

Checking the lease before writing does not help: `Worker::check_lease` does, and the pause lands
between the check and the write. **Fencing tokens**: each grant carries an increasing number (etcd
revision, ZooKeeper zxid, Chubby sequencer) and the *resource* rejects anything older than the
highest it has seen:

```cpp
// lock.hpp, Storage
bool admit(i64 token) {
    if (token < max_token) return false;  // a newer holder has been here: this one is stale
    max_token = token;
    return true;
}
```

```mermaid
sequenceDiagram
    participant C1 as Client 1
    participant L as Lock service
    participant C2 as Client 2
    participant S as Storage
    C1->>L: acquire
    L-->>C1: granted, token 33
    C1->>S: read with token 33
    Note over C1: GC pause longer than the lease
    C2->>L: acquire after expiry
    L-->>C2: granted, token 34
    C2->>S: read with token 34, storage now requires 34 or more
    C2->>S: write with token 34, accepted
    C1->>S: write with token 33
    S-->>C1: rejected, stale token
```

**Fence every access.** If only writes are checked, a stale holder can read, sleep and write
*before* the new holder's first write raises the bar; the new holder then writes a value computed
from a stale read (`gc_pause_story(Fencing::Writes, true)`). The check (4 workers, lease
1,000 ms, 10% of steps followed by a pause up to 1,500 ms, 6 seeds × 40 s): **lease only loses 66 of
1,018** acknowledged increments, **fencing writes only loses 4 of 990**, **fencing every access
loses 0 of 1,014** (75 stale operations rejected).

![Lost updates vs pause length](images/fencing.svg)

**What to look at:** below about 500 ms of pause nothing is lost (a pause hurts only if it outlasts
the *remaining* lease). Past the 1,000 ms lease, lease-only climbs to about **200 lost per 1,000**
at 3,000 ms pauses; fencing writes only stays low but not zero (it needs two unlucky pauses);
fencing every access stays at zero. In practice that is a conditional write: compare-and-set on a
version (`Txn(If(mod_revision == r))` in etcd, `WHERE version = ?` in SQL).

**Redlock** takes TTL locks on a majority of independent Redis masters. Kleppmann's critique: no
fencing token, and safety rests on bounded pauses, delays and clock drift; antirez published a
rebuttal defending those assumptions. The useful split: **efficiency locks** (overlap wastes work:
a single Redis `SET NX PX` is fine) vs **correctness locks** (overlap corrupts data: a
consensus-backed lease **and** fencing at the resource).

**When not to use it.** If the resource supports conditional writes, optimistic concurrency (read a
version, write if unchanged, retry) may replace the lock entirely.

## 14. Distributed transactions: 2PC, 3PC, Spanner and Calvin

**The problem.** A transaction spans two shards (or a database and a queue): both commit or both
abort. Atomic commit needs *unanimity*: any participant may veto.

**Two-phase commit.** Phase 1: PREPARE; a participant votes NO (and aborts) or forces a *prepared*
record, keeps its locks and votes YES; it can no longer decide alone. Phase 2: if all voted YES the
coordinator forces a *commit* record (**the commit point**), then sends COMMIT; otherwise ABORT.
**Presumed abort** (Mohan, Lindsay & Obermarck, 1986): aborts need no forced write, and a recovering
coordinator with no commit record answers ABORT.

```mermaid
sequenceDiagram
    participant C as Coordinator
    participant P1 as Participant 1
    participant P2 as Participant 2
    C->>P1: PREPARE
    C->>P2: PREPARE
    P1->>P1: force prepared record, hold locks
    P2->>P2: force prepared record, hold locks
    P1-->>C: YES
    P2-->>C: YES
    C->>C: force commit record, the commit point
    C->>P1: COMMIT
    C->>P2: COMMIT
    P1-->>C: ACK, release locks
    P2-->>C: ACK, release locks
```

1,500 random transactions in the check (3 participants, 10% NO votes, the coordinator crashing at a
random moment for 50–2,000 ms, participants crashing 20% of the time): **734 commits, 0 mixed
outcomes, 0 commits despite a NO, 0 undecided**. Two classic bugs break it: a prepared participant
that times out and aborts alone (**123/1,500 mixed**), and sending COMMIT before forcing the record
(**15/1,500**: crash in between, recover, presume abort).

**Blocking.** If the coordinator dies after the YES votes and before anyone learns the outcome,
prepared participants can neither commit (someone may have voted NO) nor abort (the coordinator may
have logged COMMIT). `blocking_demo`, 1,000 ms outage:

```
crash before_decision      cooperative=False  -> ['abort', 'abort', 'abort'], locks held 1008 ms
crash after_first_send     cooperative=False  -> ['commit', 'commit', 'commit'], locks held 1009 ms
crash after_first_send     cooperative=True   -> ['commit', 'commit', 'commit'], locks held 57 ms
```

**Cooperative termination** (ask the other participants) helps only if one already knows the
outcome or has not voted; when all are prepared and uninformed, locks stay held for the outage.

![2PC lock-hold time](images/two_pc_lock_hold.svg)

**What to look at:** about 60% of transactions finish in ~10 ms (the crash came before anyone
prepared or after everyone heard). The rest hold locks until the coordinator returns: p99
**1,966 ms**; cooperative termination barely helps (**1,948 ms**); a coordinator replicated by
consensus that fails over in 150–300 ms cuts it to **544 ms** (the rest is participants' own
crashes). Every held lock is a row other transactions queue behind.

**3PC** (Skeen, 1981) adds a pre-commit phase that avoids blocking only with bounded delays and no
partitions; under a partition the sides can decide differently, and it costs a round trip. It is
essentially unused. **The real fix is to make coordinator and participants consensus groups**:
Spanner runs 2PC between Paxos groups, so "coordinator down" lasts one election (Gray & Lamport's
Paxos Commit, 2006, is the general form); CockroachDB does it over Raft ranges with *parallel
commits* to save a round trip.

**TrueTime and commit wait.** Spanner's `TT.now()` returns $[\text{earliest}, \text{latest}]$
containing true time (GPS and atomic clocks). The uncertainty $\varepsilon$ is half the width of
this interval; the paper reports about 1 to 7 ms. A transaction takes timestamp $s \ge$
`TT.now().latest` and **waits until `TT.now().earliest` $> s$** before acknowledging, so any later
transaction gets a larger timestamp: timestamp order equals real-time order (external consistency).
The price is about $2\varepsilon$ per commit: $s$ is the right end of an interval that is
$2\varepsilon$ wide, and the left end has to move past it. (The wait overlaps with the Paxos round
trips, so the visible cost is often smaller.) CockroachDB instead uses hybrid logical clocks, a
maximum clock offset and read restarts (case study in section 16).

**Calvin** (Thomson et al., SIGMOD 2012): agree on the *order of transaction inputs* first, then
every replica executes deterministically, so no 2PC vote is needed; transactions must declare
read/write sets up front. FaunaDB's protocol was inspired by it.

| Approach | Blocks on coordinator crash | Commit path | Constraint | Use when |
|---|---|---|---|---|
| 2PC, single coordinator | yes, for the outage | 2 RTT + forced writes | none | shards of one database, fast restart |
| 3PC | not without partitions | 3 RTT | synchrony | essentially never |
| 2PC over consensus groups | no (fail-over) | 2 RTT × consensus latency | run consensus | global strongly consistent SQL |
| Deterministic (Calvin) | no | sequencing, then execution | known read/write sets | high-contention OLTP |
| Sagas ([`../architecture/`](../architecture/)) | no cross-step locks | local steps | compensations, no isolation | workflows across services |

**When not to use it.** Across services owned by different teams, 2PC couples their availability and
lock hold times; use sagas with idempotent steps or the transactional outbox
([`../architecture/`](../architecture/), [`../messaging/`](../messaging/)).

## 15. When you don't need consensus

| Shape | Instead of consensus per operation | Example |
|---|---|---|
| One owner per key | consensus only to assign ownership (a lease per shard) | Bigtable tablets (via Chubby), Kafka partition leaders (via the controller quorum) |
| Commutative updates | CRDTs ([`../replication/`](../replication/)) | counters, sets, presence |
| Idempotent work | at-least-once + idempotency keys ([`../api_design/`](../api_design/)) | payments, job runners |
| Approximate is fine | local decisions, periodic sync | rate limiters ([`../interviews/02-rate-limiter.md`](../interviews/02-rate-limiter.md)) |
| Unique IDs | coordinate once (worker id), generate locally | Snowflake ([`../interviews/04-unique-id-generator.md`](../interviews/04-unique-id-generator.md)) |
| Ordered per partition | one replicated sequencer per partition | Kafka, an exchange's sequencer ([`../interviews/23-stock-exchange.md`](../interviews/23-stock-exchange.md)) |

The principle: **consensus for the control plane, something cheaper for the data plane.** GFS and
Bigtable used Chubby to elect masters (Bigtable also to track tablet servers), never for data; Kafka
replicates data with ISR replication and keeps metadata in a consensus quorum; Kubernetes keeps
desired state in etcd while containers run without it.

## 16. Case studies

### Google Chubby: a lock service that became a name service

- **Context:** Google's coarse-grained lock service (OSDI 2006): a cell of a few replicas
  (typically five) running Paxos, one of them master. GFS and Bigtable use it to elect masters;
  Bigtable also to find tablet servers and store metadata.
- **Problem:** many teams needed leader election and small consistent metadata; few could be
  trusted to implement Paxos.
- **What they did:** a file-like API with advisory locks, sessions with KeepAlives, master-
  invalidated client caches, and **sequencers** (lock name, mode, generation number) that resource
  servers can check: fencing tokens (section 13, `lock.hpp`). The paper reports that its most
  popular use turned out to be as a name service.
- **Trade-off / what it cost:** coarse-grained only (locks held for hours); a cell outage hits every
  dependent.
- **Lesson for your interviews:** "Run consensus once as a small shared service, and hand out locks
  with fencing tokens, not a consensus library."
- **Source:** Burrows, "The Chubby lock service for loosely-coupled distributed systems", OSDI 2006.

### ZooKeeper, and Kafka's move to KRaft

- **Context:** ZooKeeper (USENIX ATC 2010) offers znodes, sessions, ephemeral and sequential nodes
  and watches, replicated with Zab. Kafka used it for controller election and cluster metadata.
- **Problem:** metadata lived in a second system to operate, and a new Kafka controller had to load
  cluster state from ZooKeeper, limiting fail-over time and partition counts.
- **What they did:** KIP-500 (2019) replaced it with **KRaft**, a Raft-based metadata quorum inside
  Kafka: metadata is a replicated log (sections 5–8) that standby controllers keep in memory.
  Production-ready for new clusters in Kafka 3.3 (2022); Kafka 4.0 (2025) removed ZooKeeper mode.
- **Trade-off / what it cost:** years of dual-mode support; Kafka now owns a consensus implementation.
- **Lesson for your interviews:** "Once metadata is a log, fail-over is replaying the log, not
  reloading a tree."
- **Source:** Hunt et al., "ZooKeeper: Wait-free coordination for Internet-scale systems", USENIX
  ATC 2010; Apache Kafka KIP-500 and release notes.

### etcd in Kubernetes: the cluster's source of truth

- **Context:** every Kubernetes object lives in etcd (Raft, usually 3 or 5 members). Controllers
  watch and reconcile; the scheduler and controller manager elect leaders with Lease objects.
- **Problem:** many controllers must agree on desired state and on who acts, across failures.
- **What they did:** linearizable reads by default (ReadIndex, section 9), revisions as a global
  order and fencing token, leases for liveness, PreVote and CheckQuorum against disruptive
  elections, and hard limits (1.5 MiB requests, 2 GiB default quota).
- **Trade-off / what it cost:** etcd is a cluster's scaling limit: every write is a Raft commit with
  fsync, so etcd disk latency becomes API latency, and big objects or event churn hurt everyone.
- **Lesson for your interviews:** "Desired state in a small consensus store, controllers reconcile,
  bulk data elsewhere."
- **Source:** etcd documentation (FAQ, tuning); Kubernetes docs on operating etcd.

### Google Spanner: TrueTime and 2PC over Paxos

- **Context:** a globally distributed database (OSDI 2012); each shard is a Paxos group with a
  long-lived leader.
- **Problem:** strictly serializable cross-shard transactions worldwide, plus lock-free snapshot reads.
- **What they did:** 2PC whose coordinator and participants are Paxos groups (no single-machine
  blocking, section 14), and TrueTime (uncertainty typically about 1–7 ms) with **commit wait**.
- **Trade-off / what it cost:** GPS and atomic-clock infrastructure; every read-write commit waits
  out the uncertainty and pays Paxos round trips, tens to hundreds of ms across continents.
- **Lesson for your interviews:** "Bounded clock uncertainty buys external consistency: wait it out
  before acknowledging."
- **Source:** Corbett et al., "Spanner: Google's Globally-Distributed Database", OSDI 2012.

### CockroachDB: multi-Raft without atomic clocks

- **Context:** a geo-distributed SQL database (SIGMOD 2020); the keyspace is split into ranges, each
  its own Raft group, so a cluster runs many thousands of groups.
- **Problem:** Spanner-like transactions on commodity clocks, and Raft overhead times range count.
- **What they did:** a **leaseholder** per range serves reads locally (lease reads, section 9);
  hybrid logical clocks with a maximum clock offset and read restarts instead of commit wait;
  *parallel commits*; follower reads; placement controls for leases and replicas (section 10).
- **Trade-off / what it cost:** correctness depends on the configured clock offset (nodes with too
  much skew shut down); not strictly serializable in every case; many groups need care
  (coalesced heartbeats, quiescing idle ranges).
- **Lesson for your interviews:** "Shard the log: one Raft group per range, transactions across."
- **Source:** Taft et al., "CockroachDB: The Resilient Geo-Distributed SQL Database", SIGMOD 2020.

### Outage: Cloudflare, November 2020, a half-failed switch and etcd

- **Context:** Cloudflare's control plane (API, dashboard) uses etcd for its database cluster
  manager's coordination.
- **Problem:** on 2020-11-02 a switch failed *partially*. Node 1 could reach node 2 but not the
  leader (node 3); node 2 reached both. Node 1 kept starting elections, node 2 kept voting for node
  3, and etcd lost write availability until the switch recovered. Seeing etcd read-only, the manager
  promoted a database replica; a defect forced rebuilding all replicas, and the overloaded primary
  degraded the API for **6 h 33 min** (success rate dipping to about 75%).
- **What they did:** made automatic promotion less eager and fixed the rebuild defect. In this
  module's terms: an asymmetric partition breaks "everyone sees the same network", the case PreVote
  and CheckQuorum (section 5) soften. Cloudflare's own postscript concedes the fault is better
  called an **omission** fault than a Byzantine one: nobody lied, some messages were lost, and
  crash-tolerant protocols can be hardened against that without BFT.
- **Trade-off / what it cost:** auto-remediation tuned for clean failures amplified a messy one.
- **Lesson for your interviews:** "Test partial partitions, and don't fail over on one signal from
  the consensus layer."
- **Source:** Cloudflare blog, "A Byzantine failure in the real world", November 2020.
- **Full analysis:** [`case_studies/postmortems.md`, incident 11](../case_studies/postmortems.md#11-cloudflare-a-half-failed-switch-etcd-and-an-eager-failover-2020-11-02): timeline, contributing factors and every fix.

### Outage: Roblox, October 2021, 73 hours on one Consul cluster

- **Context:** Consul (5 voting Raft servers + 5 non-voters) provided service discovery, health
  checks, session locking and KV; Nomad and Vault depended on it.
- **Problem:** after enabling Consul's new streaming feature, very high read/write load caused heavy
  contention, and BoltDB (which stores Consul's Raft log) hit a pathological performance issue.
  Services could not discover each other or get secrets: **73 hours** down (Oct 28–31, 2021).
- **What they did:** disabled streaming; compacted the BoltDB log store (4.2 GB file, 489 MB of
  live data and a 7.8 MB freelist rewritten on every Raft append) and planned the move to bbolt;
  removed telemetry's circular dependency on Consul; split critical services onto dedicated Consul
  clusters and started building a second data center and multiple availability zones.
- **Trade-off / what it cost:** one consensus cluster was a shared single point of failure. Bigger
  machines did not help (128-core NUMA servers made the lock contention worse): a consensus leader's
  write path is serial, so its slowest step (here BoltDB's freelist write) sets everyone's latency
  (section 10).
- **Lesson for your interviews:** "A consensus cluster's blast radius is everything that depends on
  it: isolate workloads and keep observability off it."
- **Source:** Roblox, "Roblox Return to Service 10/28-10/31 2021", January 2022.
- **Full analysis:** [`case_studies/postmortems.md`, incident 16](../case_studies/postmortems.md#16-roblox-73-hours-on-one-consul-cluster-2021-10-28): timeline, contributing factors and every fix.

### MongoDB and Jepsen: when replication is not quite consensus

- **Context:** Jepsen (Kyle Kingsbury) tests databases under partitions with a checker like section 3's.
- **Problem:** its MongoDB analyses (2013, 2015) found lost acknowledged writes and stale
  reads under partitions; the 2017 analysis of 3.4.0-rc3 found the original replication protocol
  (v0) could lose majority-acknowledged updates, and bugs in the Raft-like v1.
- **What they did:** adopted protocol v1, added `majority` (3.2) and `linearizable` (3.4) read
  concerns, fixed the bugs, and put Jepsen tests in CI.
- **Trade-off / what it cost:** linearizable reads cost a majority round trip; weaker concerns stay
  the faster defaults.
- **Lesson for your interviews:** "Ask which write and read concern a guarantee assumes, and who ran
  a Jepsen-style test."
- **Source:** Kingsbury, Jepsen analyses of MongoDB (2013, 2015, 2017), jepsen.io.

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing consensus | "use etcd for the leader" | keeps only state that needs linearizability on the consensus path | consensus guards ownership and metadata; data-plane writes never wait on a global quorum |
| Correctness | trusts the lock | fencing tokens at the resource, idempotent retries | asks what happens between lease expiry and the resource noticing, and makes the resource enforce it |
| Failure handling | 3 or 5 nodes | spread across failure domains; PreVote/CheckQuorum | tests partial partitions, slow disks, clock jumps; limits automation acting on consensus health |
| Placement | "a write is a round trip" | computes majority-th RTT, pins leaders | decides region survival vs latency per dataset; home-region partitioning |
| Operability | leader-change dashboard | alerts on fsync and commit latency, term churn, DB size | owns blast radius: clusters per failure domain or workload tier, no circular dependencies |

- **The question behind the question.** "Design a distributed lock" means "show me a lock cannot
  protect a resource by itself": lease + fencing + idempotent resource, then when Redis is enough.
- **Second-order effects.** Cloudflare and Roblox were outages of systems *around* consensus
  clusters. Count dependents, not replicas.
- **How it ages.** A coordination cluster sized for 50 services meets 500 in three years; plan the
  split before the leader's fsync latency is everyone's p99.
- **Cost at scale.** Consensus on the data path multiplies storage and cross-zone traffic by the
  replication factor. A month has 30 × 86,400 s = 2.6 million seconds, so 1 GB/s replicated to 2
  remote replicas is $1 \times 2 \times 2.6 = 5.2$ million GB (5.2 PB) of transfer per month,
  roughly \$50–100k at \$0.01–0.02/GB.
- **Migration.** Move ownership first: leases from the new store, the resource accepting the higher
  of two fencing epochs, then retire the old store.
- **Build vs buy.** Your own Raft is a multi-year commitment (membership, snapshots, disk faults,
  upgrades): use a mature library or service, and own the Jepsen-style test harness.

## 18. Practical tips, debugging and common interview mistakes

- **Watch term churn.** Rising terms without server failures mean spurious elections (GC pauses,
  slow fsync, asymmetric partitions). Fix the disk and enable PreVote/CheckQuorum before tuning.
- **fsync latency is commit latency.** Keep the WAL on fast, dedicated disks.
- **Odd sizes across failure domains.** Four servers tolerate one failure, like three.
- **Decide reads explicitly.** Name which reads are linearizable (ReadIndex/log) and which accept
  staleness; "read from the leader" is not an answer (section 3).
- **Timeouts are not failures.** A timed-out write may have committed: sessions or idempotency keys.
- **Debug with a deterministic simulator:** replay the failing seed, print every message.
- **Interview mistakes:** "CAP: pick two"; a Redis lock for correctness without fencing; ignoring
  failure domains; forgetting the client-to-leader hop; 2PC across microservices; calling Raft
  "eventually consistent"; leader reads called linearizable without ReadIndex or leases.

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What are the properties of consensus, and which does FLP say you cannot guarantee?
   <details><summary>Answer</summary>

   Agreement, validity, termination. FLP: with asynchrony and one possible crash, no deterministic
   protocol guarantees termination. Protocols keep safety always and get liveness under partial
   synchrony with randomized timeouts.

   **Follow-up:** FLP says termination cannot be guaranteed, yet etcd elects leaders every day.
   Which assumption do real systems relax? — Partial synchrony: the network is eventually timely
   (Dwork, Lynch and Stockmeyer), and randomized timeouts make livelock improbable. Safety never
   depends on timing, only liveness, so a hostile network can stall Raft but never make it
   disagree.

   </details>
2. [Senior] Define linearizability; contrast serializability and strict serializability.
   <details><summary>Answer</summary>

   Linearizable: each op on an object takes effect at one instant inside its interval, so real
   time is respected; it is local (per object). Serializable: transactions in *some* serial order,
   maybe not real-time order. Strict serializable: both (Spanner's external consistency).

   **Follow-up:** Is a Redis primary with asynchronous replicas linearizable? — No: a failover
   can lose acknowledged writes and replica reads are stale; even primary reads are not
   linearizable across a failover, because a deposed primary can keep serving. Redis's own docs
   say `WAIT` does not make it strongly consistent.

   </details>
3. [Senior] Why $2f + 1$ servers for $f$ crash failures, and why is 4 a bad size?
   <details><summary>Answer</summary>

   Progress needs a live majority and safety needs quorums to intersect; with $2f + 1$ the majority
   $f + 1$ survives $f$ failures. Four needs 3 for a majority, so it still tolerates one failure,
   with a slower quorum and more ways to fail than 3.

   **Follow-up:** Five nodes across three zones as 2-2-1, or three nodes as 1-1-1: what does
   each survive? — Both survive one zone. With 2-2-1, losing the one-node zone leaves 4 of 5, so
   one more node can fail; losing a two-node zone leaves 3 of 5 and no further failure is
   tolerated. 1-1-1 after a zone loss has 2 of 3 and no margin at all.

   </details>
4. [Senior] What does CAP actually say, and what does PACELC add?
   <details><summary>Answer</summary>

   With partitions possible you cannot be both linearizable and available to every non-failed
   node; during a partition you refuse (CP) or serve stale (AP). PACELC: else, latency vs
   consistency. Raft is PC/EC; Dynamo-style stores are PA/EL.

   **Follow-up:** During a partition the minority side of a CP store still gets reads. What may
   it answer? — Nothing linearizable. It may serve explicitly stale reads if the API says so:
   etcd's serializable reads, follower reads at a past timestamp in Spanner or CockroachDB. The
   contract has to name the staleness, not hide it.

   </details>
5. [Senior] Walk through a Raft election, including a split vote.
   <details><summary>Answer</summary>

   On timeout a follower increments its term, votes for itself and sends RequestVote with its last
   log index and term. Voters grant once per term to an up-to-date log; a majority makes a leader,
   which heartbeats. On a split vote nobody wins; randomized timeouts make one candidate retry first
   in a higher term.

   **Follow-up:** Two candidates keep splitting the vote term after term. What do you check? —
   That the timeout spread is several one-way delays wide, that each node seeds its randomness
   independently (identical seeds after a simultaneous restart give identical timeouts), and
   that GC pauses or a shared timer tick are not lining the timers up.

   </details>
6. [Staff] Why randomize election timeouts, and how much?
   <details><summary>Answer</summary>

   To break symmetry. Here 150–150 ms left 139 of 200 trials leaderless after 10 s, 150–155 ms gave
   a 300 ms median, and 150–175 ms or wider finished in one round 88–97% of the time. The spread
   should be several one-way delays.

   **Follow-up:** Why not use a huge spread, say 150–3,000 ms? — The lower bound sets how fast a
   dead leader is noticed, and the spread sets how long a split vote takes to resolve, so a huge
   spread lengthens the worst-case failover by seconds. Keep the minimum above the heartbeat
   interval plus jitter and the spread a few delays wide; more buys nothing.

   </details>
7. [Senior] State Log Matching and how AppendEntries enforces it.
   <details><summary>Answer</summary>

   Same index and term means identical logs up to there. AppendEntries carries the previous index
   and term; followers accept only on a match. With one entry per index per term per leader,
   induction gives the property; conflicting suffixes are truncated.

   **Follow-up:** A follower holds entries from a term that never committed. What happens to
   them? — The new leader's consistency check fails at those indexes, it backs `nextIndex` down
   (a whole term at a time with the conflict hint) until the logs match, and the follower
   truncates the uncommitted suffix. No client was ever told those writes succeeded, so nothing
   visible is lost.

   </details>
8. [Staff] What is the election restriction, and what breaks without it?
   <details><summary>Answer</summary>

   Vote only for a candidate whose (last term, last index) is at least yours. A committed entry is
   on a majority, a winner needs a majority, so a voter in the intersection forces the winner to
   hold it (Leader Completeness). Without it, 51 of 100 fuzz runs here break safety.

   **Follow-up:** Is 'the longest log wins' ever right? — Not in general: a long log full of
   old-term entries can be missing a committed entry of a newer term. Exercise 1 makes exactly
   that change and the safety checks fail; compare (last term, last index), in that order.

   </details>
9. [Staff] Explain Figure 8: why not commit an older-term entry once it is on a majority?
   <details><summary>Answer</summary>

   A server whose last entry has a newer term can still win (its log is more up-to-date by term)
   and overwrite it. So leaders commit by counting only current-term entries; older ones commit
   indirectly beneath them. The broken rule applies two commands at index 2 in `figure8_scenario`.

   **Follow-up:** Prove that once the new leader's no-op (term $T$, index $j$) commits, an
   older-term entry at index $i < j$ can never be overwritten, although nobody counted its
   replicas. — The no-op is on a majority $M$; by Log Matching every server in $M$ holds the same
   prefix up to $j$, so the same entry at $i$. Any later leader needs a vote from some server in
   $M$, and the election restriction makes its log at least as up-to-date as that voter's (last
   term $\ge T$); by induction over terms (Leader Completeness) it holds index $j$ with term $T$,
   and Log Matching again forces the identical entry at $i$. Counting replicas of $i$ directly
   gives no such guarantee: a server whose last term is newer than $i$'s but lacks $i$ can still
   win (Figure 8). The proof leans on a current-term entry, which is why the no-op exists.

   </details>
10. [Staff] Why does a new leader append a no-op?
    <details><summary>Answer</summary>

    Because of Figure 8 (question 9): earlier-term entries commit only beneath a current-term
    entry. The no-op commits them in one round trip without waiting for a client write, and tells
    the leader the real commit index, which it needs before serving linearizable reads (its
    `commitIndex` may lag the point the previous leader reached, so it could miss an acknowledged
    write).

    **Follow-up:** The new leader already holds a lease (a majority acknowledged it, and voters
    refuse elections for an election timeout). Can it serve a lease read before its no-op
    commits? — No. The lease proves no *other* leader can commit; it says nothing about what is
    already committed. The previous leader may have committed and acknowledged index $k$, while
    the new leader's `commitIndex` is still below $k$ and it has not applied it, so a local read
    misses an acknowledged write. Lease reads need both conditions: a valid lease **and** a
    committed entry of the current term. In `raft.hpp` the `_committed_in_term()` guard runs
    before the lease check in `_read`; exercise 3 removes it.

    </details>
11. [Senior] What must be persisted, and what breaks if `votedFor` is not?
    <details><summary>Answer</summary>

    currentTerm, votedFor and the log, before replying. Without votedFor a server can vote, restart
    and vote again in the same term: two leaders in one term (`forgotten_vote_scenario`).

    **Follow-up:** The disk acknowledges fsync from a volatile write cache. What breaks? — An
    entry counted toward a majority can vanish on power loss, so a committed entry can be lost
    or overwritten, and a forgotten `votedFor` allows two votes in one term. Raft assumes
    durable storage: use drives with power-loss protection or disable volatile caches.

    </details>
12. [Staff] How do you make writes exactly-once on top of Raft?
    <details><summary>Answer</summary>

    Clients retry (at-least-once); the state machine deduplicates with sessions: per-client sequence
    numbers and the last result, replicated, snapshotted, expired by log timestamps.

    **Follow-up:** Sessions expire after an hour and a client retries a two-hour-old request.
    What happens? — The dedup record is gone, so the state machine must reject the request as
    'session expired' rather than run it twice; the client then reconciles. Expiry is driven by
    timestamps in the log, so every replica expires the session at the same point.

    </details>
13. [Staff] Compare log reads, ReadIndex and lease reads.
    <details><summary>Answer</summary>

    Log: replicate the read, costs a commit. ReadIndex: note the commit index, confirm leadership
    with one heartbeat round, wait to apply; no disk. Lease: no network while a majority-acked lease
    holds; needs bounded drift and voters that refuse elections during the lease. Plain local reads
    are unsafe (7/100 fuzz runs here).

    **Follow-up:** Your lease is 0.9 × the minimum election timeout $E$. Which clock drifting in
    which direction breaks it, and which read mode fails? — The lease is timed on the leader's
    clock, the vote refusal on the followers' clocks. A clock with rate $r$ (1 = perfect) needs
    $E / r$ of real time to count $E$, so the lease is safe while
    $0.9 E / r_{\text{leader}} \le E / r_{\text{follower}}$, that is
    $r_{\text{follower}} / r_{\text{leader}} \le 1/0.9 \approx 1.11$: followers up to 11% fast, or a
    leader up to 10% slow. A leader clock running **slow** (say 20% slow: its lease lasts
    $0.9/0.8 = 1.125$ times $E$ of real time) or follower clocks running **fast** lets followers
    elect a successor that commits writes while the old leader still serves lease reads: stale data.
    A leader clock running fast only ends the lease early (more ReadIndex fallbacks). ReadIndex and
    log reads use no clocks and stay correct, which is why leases are the optimization, not the
    default.

    </details>
14. [Staff] Estimate commit latency for replicas in us-east (leader), us-west and Europe (RTTs 65 and
    80 ms, fsync 0.5 ms), and for a client in Europe.
    <details><summary>Answer</summary>

    Majority 2: $65 + 0.5 = 65.5$ ms. The European client adds its ~80 ms round trip to the leader:
    about 145 ms. Levers: leader placement, home-region data.

    **Follow-up:** Europe now produces half the writes. Do you move the leader? — Moving it just
    shifts the 80 ms penalty to US clients. Shard by home region instead: one Raft group per
    region's data, each with its leader near its writers and a majority that still spans
    regions, plus follower reads for reads that tolerate bounded staleness.

    </details>
15. [Staff] How can 9 servers have a lower p99 commit latency than 3?
    <details><summary>Answer</summary>

    The commit waits for an order statistic (4th of 8), not the slowest, and a middle order
    statistic of many has a tighter tail. Measured: p99 18.85 ms (3) vs 16.85 ms (9), or 17.2 vs
    14.5 ms when no follower is still busy with the last write; waiting for all grows to 32.2 ms.
    The leader's fan-out still grows.

    **Follow-up:** So why not run 9 voters everywhere? — The leader sends every entry 8 times,
    so the bandwidth cap per group drops 4× against 3 voters, and elections and membership
    changes involve more machines, for a small tail gain. Add non-voting learners or read
    replicas for read scale.

    </details>
16. [Staff] Your control plane's API p99 doubled after moving etcd to network disks. Why, and what now?
    <details><summary>Answer</summary>

    A write commits when a majority of servers has it on disk. All of them moved to slow disks, so
    no fast majority is left: commit ≈ RTT + fsync, and network disks have slower, spikier fsync.
    Move the WAL to local SSD; watch `etcd_disk_wal_fsync_duration_seconds`, backend commit duration
    and leader changes.

    **Follow-up:** Local SSD is not an option (managed Kubernetes on network volumes). What
    else? — Put the WAL on its own provisioned-IOPS volume, raise the heartbeat and election
    timeouts so fsync spikes do not cause leader churn, cut write load (lease and watch churn,
    compaction) and alert on WAL fsync p99, which etcd's docs want below about 10 ms.

    </details>
17. [Staff] Design leader election for a cron scheduler on ZooKeeper or etcd.
    <details><summary>Answer</summary>

    Ephemeral sequential node (or a key on a lease); lowest wins; others watch their predecessor.
    The leader stamps dispatches with its sequence number or revision as a fencing token that the
    job store checks. On session or lease loss it stops at once and rejoins as a candidate.

    **Follow-up:** The leader's lease expired but a dispatch it sent earlier reaches the job
    store afterwards. Safe? — Only if the store checks the fencing token (the revision) and
    rejects anything older than the newest it has seen; otherwise the job runs twice. Make
    dispatch idempotent per (job, tick) as a second line of defence.

    </details>
18. [Senior] Why is a lease not enough? What is a fencing token?
    <details><summary>Answer</summary>

    A holder can pause past its lease and act after someone else got the lock; checking first does
    not help. A fencing token increases per grant and the resource rejects older ones. Here:
    lease-only loses 66 of 1,018 increments, fencing every access loses 0.

    **Follow-up:** The resource cannot check tokens (an object store). What now? — Use its
    conditional writes (compare an ETag or version and fail if it changed), or write versioned
    keys that embed the token so readers take the highest, or route writes through a small
    service that checks tokens before writing.

    </details>
19. [Staff] Is Redlock safe? When is a Redis lock fine?
    <details><summary>Answer</summary>

    Kleppmann: no fencing, and safety needs bounded pauses, delays and drift; antirez argued those
    hold in practice. For efficiency locks a single `SET NX PX` is fine; for correctness use a
    consensus lease plus fencing.

    **Follow-up:** Billing already uses Redlock to pick a leader. What do you do this quarter? —
    Size the blast radius of two leaders (duplicate charges?), add idempotency keys at the
    payment provider so a double run cannot double-charge, log and alert on overlapping holders,
    and plan the move to an etcd or ZooKeeper lease with fencing; do not rewrite everything at
    once.

    </details>
20. [Senior] Explain 2PC, why it blocks, and what presumed abort saves.
    <details><summary>Answer</summary>

    Prepare (force a prepared record, vote), then the coordinator forces the decision and sends it.
    A prepared participant cannot decide alone, so a coordinator crash between votes and decision
    holds its locks for the outage (1,008 ms for 1,000 ms here). Presumed abort: no forced write for
    aborts; no record means abort.

    **Follow-up:** The coordinator logged commit and then lost its disk. What happens to
    prepared participants? — They can ask each other: if any participant saw the decision, or
    never voted yes, they can decide. If all voted yes and none heard, they block until the
    coordinator's log is recovered, which is why Paxos Commit replicates that log.

    </details>
21. [Staff] Why not 3PC, and what do Spanner and CockroachDB do?
    <details><summary>Answer</summary>

    3PC avoids blocking only without partitions and costs a round trip. They make coordinator and
    participants consensus groups, so an outage is one election (p99 lock hold 544 ms vs 1,966 ms in
    the simulation).

    **Follow-up:** The participant group's leader dies mid-transaction. What does the client
    see? — A stall of about one election, not a failure: the prepared record is in the group's
    replicated log, so the new leader finishes the protocol. Locks are held for that election,
    so the latency spike shows up on every transaction touching those rows.

    </details>
22. [Staff] What is TrueTime commit wait and what does it buy?
    <details><summary>Answer</summary>

    Pick $s \ge$ `TT.now().latest`, wait until `TT.now().earliest` $> s$, then acknowledge. Later
    transactions get larger timestamps, so timestamp order is real-time order: external
    consistency and lock-free snapshot reads, for about 2ε per commit.

    **Follow-up:** You have no atomic clocks and NTP gives ε ≈ 100 ms. Now what? — Commit wait
    of ~200 ms per write is too slow. CockroachDB's answer is HLC timestamps plus an uncertainty
    interval (500 ms maximum offset by default): reads that meet a value inside the interval
    restart at a higher timestamp, which gives serializable transactions but not Spanner's
    external consistency. Tighter bounded clocks (AWS's ClockBound) make a TrueTime-style wait
    cheaper.

    </details>
23. [Staff] Node A can't reach leader C but reaches B; B reaches both. What happens in Raft, and how do
    PreVote and CheckQuorum help?
    <details><summary>Answer</summary>

    A calls elections in higher terms; B adopts them and rejects C's heartbeats, so C steps down;
    A and C then tie or flap through B and writes stall (Cloudflare 2020). With PreVote, B (still
    hearing C) refuses A's pre-vote, so terms do not rise; CheckQuorum makes a cut-off leader step
    down.

    **Follow-up:** PreVote and CheckQuorum are on and the leader still changes every few
    minutes. What next? — Look at the leader itself: fsync stalls, GC pauses or CPU starvation
    that delay heartbeats past the election timeout are real failures to the followers.
    Correlate leader changes with disk and pause metrics before touching timeouts.

    </details>
24. [Principal] One ZooKeeper ensemble serves 300 services. What is your three-year plan?
    <details><summary>Answer</summary>

    Risks: correlated failure (Roblox), noisy neighbours, upgrade bottleneck. Inventory uses, move
    data out, split by failure domain and workload tier with quotas and SLOs, standardize clients
    with fencing, keep observability independent, run partition and slow-disk game days. Track
    dependents per cluster, commit p99, term churn.

    **Follow-up:** Finance asks why you want 15 ensembles instead of one. Answer in dollars. —
    At 3 VMs of ~\$140/month each, 15 ensembles cost about \$6,300/month. Compare that with the
    expected cost of one correlated outage of every dependent service (Roblox's 2021 Consul
    outage lasted 73 hours); bounding the blast radius is cheap insurance.

    </details>
25. [Principal] When do you argue *against* strong consistency for a new product's data?
    <details><summary>Answer</summary>

    When writes commute or have one owner, staleness is tolerable, and cross-region latency or
    availability matter more (feeds, presence, mergeable carts). Use causal or read-your-writes,
    CRDTs or per-key owners; keep linearizability for uniqueness, money and leadership. Global
    consensus costs a majority round trip per write (40–80 ms across continents here).

    **Follow-up:** Product wants usernames globally unique and sign-up available during a region
    outage. Reconcile. — Uniqueness needs coordination, so put the username registry in one
    consensus group with voters in three or more regions: it keeps working through the loss of
    any one region, and only a region cut off from the majority cannot sign users up. If even
    that is unacceptable, accept provisional names and resolve conflicts later, a UX cost to
    state explicitly.

    </details>

## 20. Exercises

1. **Break the up-to-date check.** In `_log_up_to_date`, compare only log lengths. Predict which
   check fails, run `./run consensus/consensus_check`, and explain why a longer log of older terms
   is not more up-to-date.
   <details><summary>Observed</summary>

   Four lines fail: "Leader Completeness" (49 violations), "State Machine Safety" (157
   violations), "replicas converge to identical state machines after healing" (299/300 runs) and
   "client histories through Raft are linearizable" (2 violations). A server with many old-term
   entries wins an election and overwrites a committed entry of a newer term. Election Safety and
   Log Matching still hold: one leader per term and identical prefixes are not what broke.

   </details>
2. **Break AppendEntries idempotence.** In `_on_append_entries`, truncate at `m.prev_index + 1`
   unconditionally: before the loop, add
   `log.erase(log.begin() + std::max<i64>(0, m.prev_index - snap_index), log.end());`.
   Which property fails? Then try it with `.duplicate = 0, .long_delay = 0` in `fuzz_run` and
   explain the difference.
   <details><summary>Observed</summary>

   Four lines fail: "Leader Completeness" (280 violations), "State Machine Safety" (608 violations,
   10,130 entries committed), "replicas converge ..." (169/300 runs) and "client histories through
   Raft are linearizable" (11 violations, 130 operations never answered). A delayed or duplicated
   AppendEntries for an older prefix now cuts off entries the follower already acknowledged, some of
   them committed. With `.duplicate = 0, .long_delay = 0` the same four lines fail, but far less
   (17, 56, 252/300 and 1): the uniform 1–12 ms delays still reorder a heartbeat behind a newer
   AppendEntries, so removing duplicates and stragglers only makes the bug rarer. Idempotence must
   not depend on the network's manners.

   </details>
3. **Break the read guard.** Remove the `_committed_in_term()` guard (the line starting with
   `if (!_committed_in_term())`) in `_read`. Predict which line fails, and in which read mode. Then
   print `check_history(r.history).explanation` for every failing fuzz seed (loop over `fuzz_config`
   and `fuzz_run` as `check_raft_fuzz` does) and explain one history.
   <details><summary>Observed</summary>

   Only "client histories through Raft are linearizable" fails (3 violations; 14,453 ops). All
   three are seeds in **lease** mode on 3 servers: seed 59 prints `key y: no valid next
   operation among: c1 get(y) = None [540, 757]` (seeds 197 and 239 are alike). A put of y had
   already been acknowledged before 540 ms, yet a newly elected leader answered None: it served
   the read before committing its no-op (from its lease, or with a stale read index), so its
   state machine did not yet hold everything the previous leader had committed. The seeds in
   ReadIndex mode stayed clean only because the heartbeat round that confirms leadership usually
   also commits the no-op before the read is served: luck, not a guarantee (question 10's
   follow-up).

   </details>
4. **Pipelining.** Allow $k$ AppendEntries in flight per follower; measure `drain_throughput` at
   batch 16 for $k = 1, 2, 4, 8$ against $\min(kB/(\text{RTT}+\text{fsync}), \text{cap})$.
   Success criteria (reference, RTT 0.5 ms, fsync 1 ms, 3 servers): formula 10,667, 21,333,
   42,667 and 85,333 commits/s for $k$ = 1, 2, 4, 8 (cap 625k/s); today's $k = 1$ measures
   10,432/s. Each measured point within 10% of the formula, and a check that a follower never
   applies entries out of order when pipelined RPCs arrive reordered.
5. **Membership changes.** Add single-server `AddServer`/`RemoveServer` log entries with a learner
   phase, fuzz them, then reproduce the 2015 bug by changing membership before the new leader
   commits an entry of its term.
   Success criteria: 0 safety violations over the check's 300 fuzz seeds with random adds and
   removes; a scripted scenario that reproduces the bug (two leaders in one term, or a committed
   entry lost) when the "commit an entry of your term first" rule is switched off, and 0
   violations with it on: the same pattern as the Figure 8 negative control.
6. **PreVote and CheckQuorum.** Implement both, add an asymmetric-partition fault (cut one link),
   and measure term churn and write unavailability with and without them.
   Success criteria (reference): in plain Raft each election timeout of the cut follower (mean
   225 ms for 150–300 ms) that fires while it cannot hear the leader bumps the term and deposes
   that leader, so you see at least one leader change, and one every few hundred ms while the
   old leader keeps winning; with PreVote and CheckQuorum, 0 term bumps and 0 leader changes for
   the whole cut. Report both over 100 seeds with a 10 s cut.
7. **Leases under drift.** Give each node a clock running at $1 \pm \delta$; find the largest safe
   `lease_fraction` for each $\delta$ and show the checker catching a larger one.
   Success criteria (reference): let $E$ be the minimum election timeout and $x$ the
   `lease_fraction`. A leader at $1 - \delta$ holds its lease for $x E / (1 - \delta)$ of real time;
   followers at $1 + \delta$ refuse to vote for only $E / (1 + \delta)$. The first must not be
   longer than the second, so the lease is safe if and only if $x \le (1-\delta)/(1+\delta)$: 0.905
   at $\delta = 0.05$, 0.818 at 0.1, 0.667 at 0.2. Your fuzz shows 0 violations at the bound and at
   least one linearizability violation well above it (e.g. 1.0 at $\delta$ = 0.2); if 300 random
   seeds find none, script the worst case (slowest leader, fastest followers, partition at once).
8. **Paxos Commit.** Replace the 2PC coordinator with a 3-node Raft group from `raft.hpp` and redraw
   `two_pc_lock_hold.svg`.
   Success criteria (reference: with the 2PC coordinator down 1,000 ms, prepared participants
   hold locks 1,008 ms, check section 7): after the coordinator group's leader crashes, locks are
   held for about one election (150–300 ms timeouts plus a commit), median under 400 ms, with 0
   mixed outcomes over 1,500 transactions.
9. **Faster checking.** Measure `states_explored` and the time on long histories from
   `random_history`, add one optimization (Lowe's just-in-time linearization, or pruning impossible
   reads), and keep 100% agreement with `brute_force`.
   Success criteria (reference, measured here, linearizable histories with 5 processes): 2,000 ops
   take ~2,670 states and about 5 ms; 20,000 ops take ~26,900 states and about 0.7 s: 10 times the
   ops, more than 100 times the time. The state count is already ~1.3 per op; the time goes to the
   $O(n)$ work at every state (the horizon scan, and the loop over operations that already have
   their place). `search` also uses one stack frame per op, so a long enough history overflows the
   stack: first make the search iterative. Target ≥ 5× less time on the 20,000-op histories with
   1500/1500 agreement.
10. **Design.** With the [`../principal/`](../principal/) template, write a one-page design for a
    cron scheduler (thousands of jobs, exactly one runner per tick, survive a zone loss) that uses
    consensus only for leadership and fencing; compare with
    [`../interviews/19-job-scheduler.md`](../interviews/19-job-scheduler.md).

    Success criteria:
    - Shows why each tick runs at most once: a fencing token checked by the job store, plus
      idempotent dispatch per (job, tick).
    - Failover time with your numbers and how many ticks can be late during it. Reference: with
      etcd's defaults (100 ms heartbeat, 1,000 ms election timeout) a new coordination leader
      takes ~1–2 s; if job ownership is a lease with a 10 s TTL, the scheduler fails over in
      ~10–12 s, so at most one tick of a 1-minute job is late and none is run twice.
    - Survives a zone loss with the voter placement stated (e.g. 3 or 5 voters over 3 zones).
    - Names what consensus is *not* used for (job payloads, history) and where those live.
    - States the blast radius if the coordination cluster is down and the fallback behaviour.
11. **Design.** A multi-region inventory must never oversell, but most reads may be stale. Choose
    placement, leaders and read paths per data type, estimate write p50 with `quorum_latency.hpp`,
    and say where you refuse writes during a partition.

    Success criteria:
    - Write p50 per region from `quorum_latency.hpp` for your placement. Reference (fsync 0.5 ms):
      3 US regions 25.5 ms with the leader in us-central, 3 continents 80.5 ms, 5 regions
      40.5 ms; a client in the farthest region adds its round trip to the leader (65.5, 240.5
      and 170.5 ms in the "farthest client" column).
    - Names the trade-off per data type (stock counts linearizable, catalog and prices stale-ok).
    - Says which side refuses writes in a partition and what the user sees there.
    - Costs the replicas: VMs × \$/month plus cross-region transfer for the write rate you assume.
      Reference: 5 voters at ~\$140/month = \$700/month; 1,000 writes/s × 500 bytes × 4
      followers = 2 MB/s ≈ 5.2 TB/month ≈ \$104/month at \$0.02/GB.
    - Scores >= 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

## 21. Resources

- Ongaro & Ousterhout, *In Search of an Understandable Consensus Algorithm*, USENIX ATC 2014;
  Ongaro, *Consensus: Bridging Theory and Practice*, Stanford PhD thesis, 2014. https://raft.github.io/
- Lamport, *The Part-Time Parliament*, TOCS 1998; *Paxos Made Simple*, 2001; Howard & Mortier,
  *Paxos vs Raft*, PaPoC 2020; Howard, Malkhi & Spiegelman, *Flexible Paxos*, 2016 (arXiv:1608.06696).
- Fischer, Lynch & Paterson, *Impossibility of Distributed Consensus with One Faulty Process*, JACM
  1985; Dwork, Lynch & Stockmeyer, *Consensus in the Presence of Partial Synchrony*, JACM 1988.
- Gilbert & Lynch, *Brewer's Conjecture...*, SIGACT News 2002; Brewer, *CAP Twelve Years Later*,
  IEEE Computer 2012; Abadi, *Consistency Tradeoffs in Modern Distributed Database System Design*,
  IEEE Computer 2012.
- Herlihy & Wing, *Linearizability*, TOPLAS 1990; Wing & Gong, *Testing and Verifying Concurrent
  Objects*, JPDC 1993; Lowe, *Testing for Linearizability*, 2017; Jepsen, https://jepsen.io/analyses
- Burrows, *Chubby*, OSDI 2006; Hunt et al., *ZooKeeper*, USENIX ATC 2010; Corbett et al.,
  *Spanner*, OSDI 2012; Taft et al., *CockroachDB*, SIGMOD 2020; Thomson et al., *Calvin*, SIGMOD 2012.
- Gray & Lamport, *Consensus on Transaction Commit*, TODS 2006; Mohan, Lindsay & Obermarck, R\*
  transaction management (presumed abort), TODS 1986; Skeen, *Nonblocking Commit Protocols*, SIGMOD 1981.
- Gray & Cheriton, *Leases*, SOSP 1989; Kleppmann, *How to do distributed locking*, 2016; antirez,
  *Is Redlock safe?*, 2016; Kleppmann, *Designing Data-Intensive Applications*, chapters 8–9, 2017.
- Postmortems: Cloudflare, *A Byzantine failure in the real world*, 2020; Roblox, *Return to
  Service 10/28-10/31 2021*, 2022.
