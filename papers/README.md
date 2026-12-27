# Papers: read one core section, implement or verify it, log it

The habit: **read one core section of a paper and turn it into running code or a measured
number the same day**. Not skimming abstracts, not collecting PDFs. A paper counts as done only
when its key mechanism runs in this repo (or a claim from it is reproduced by a simulation
here), a check proves it right, and the session is logged at the bottom of this page.

Systems papers are different from ML papers: most describe a whole system, and the part worth
your time is usually one mechanism (a quorum rule, a compaction policy, a watermark definition)
plus the one evaluation figure that justifies it. Read the abstract, the design section for that
mechanism, and that figure. Skip the rest until you need it.

> **How to use this page:** pick the next unchecked row, read only the part named in "What to
> implement / verify", open the file in "Where" (✅: the module already implements it, so
> re-derive it from the paper and compare with the code line by line) or do the exercise or
> addition (🛠: your job), run the module's `*_check`, then add a line to the log in
> section 4.

## Files

| File | What it is |
|------|------------|
| `README.md` | This page: 106 papers and RFCs mapped to the code that implements them, books, further reading, and the implementation log. |

---

## 1. Reading list, mapped to code

"Where" is the file that implements the mechanism (✅) or the exercise / addition that is your
job (🛠). "Exercise N" is the numbered exercise in that module's README. "Your addition" means no
exercise exists yet: write it in that module folder in C++20, with only the standard library and
`common/`, and add a check in the module's style (a brute-force or closed-form reference, seeded
trials, one negative control).

What "verify" means here, from strongest to weakest:

1. **Implement and check** the mechanism against a brute-force reference or an invariant.
2. **Reproduce a number** from the paper with a simulation (a formula, a ratio, the shape of a
   curve), and explain any gap.
3. **Show the failure** the paper prevents: a negative control that breaks when you remove the
   mechanism.

### Foundations and time

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Lamport (1978), *Time, Clocks, and the Ordering of Events in a Distributed System*, CACM | Happened-before and logical clocks: if event $a$ can have influenced event $b$ (written $a \to b$), its clock value is smaller: $a \to b \Rightarrow C(a) < C(b)$. The converse fails: on two machines that never talk, $C(a) = 1$ and $C(b) = 5$ say nothing about which event came first. Then vector clocks, which recover the converse; compare both with the brute-force happened-before relation on random histories. | ✅ `replication/clocks.hpp` (`LamportClock`, `vc_compare`, `happens_before_matrix`) |
| [ ] | Kulkarni, Demirbas et al. (2014), *Logical Physical Clocks*, OPODIS | Hybrid logical clocks: timestamps that stay within the clock-skew bound of physical time and still respect causality; contrast with last-writer-wins on skewed wall clocks. | ✅ `replication/clocks.hpp` (`HLC`, `lww_lost_writes`) |
| [ ] | Fischer, Lynch & Paterson (1985), *Impossibility of Distributed Consensus with One Faulty Process*, JACM | No code for the proof (read the bivalence argument). Verify its practical face: with identical election timeouts Raft can split votes indefinitely; randomized timeouts make termination likely, never guaranteed. | ✅ `consensus/experiments.hpp` (`election_trial`, the `(150, 150)` timeout row) |
| [ ] | Gilbert & Lynch (2002), *Brewer's Conjecture and the Feasibility of Consistent, Available, Partition-Tolerant Web Services*, SIGACT News | The theorem as one experiment: cut a 5-node cluster 2/3 and measure that the minority side refuses every write while the majority keeps committing. | ✅ `consensus/experiments.hpp` (`partition_timeline`) |
| [ ] | Brewer (2012), *CAP Twelve Years Later: How the "Rules" Have Changed*, IEEE Computer | Partition mode and recovery: keep accepting writes on both sides, then merge (CRDTs) or compensate. Compare write availability of a strict quorum with a sloppy one at the same node failure rate. | ✅ `replication/crdt.hpp`, `replication/leaderless.hpp` (`write_availability`) |
| [ ] | Abadi (2012), *Consistency Tradeoffs in Modern Distributed Database System Design*, IEEE Computer | PACELC: even without a partition you trade latency for consistency. Commit latency = RTT to the majority-th closest replica, counting the leader itself as the first (with 3 replicas: the nearest follower); staleness probability as a function of R, W (replicas read and written) and time. | ✅ `consensus/quorum_latency.hpp` (`commit_latency`), `replication/leaderless.hpp` (`pbs_consistency`) |
| [ ] | Herlihy & Wing (1990), *Linearizability: A Correctness Condition for Concurrent Objects*, ACM TOPLAS | The definition (real-time order + a legal sequential history) as a checker: search for linearization points with memoization and per-key decomposition, checked against a brute-force oracle and five classic anomalies. | ✅ `consensus/linearizability.hpp` (`check_key`, `brute_force`, `known_bad_histories`) |

### Storage engines

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Bayer & McCreight (1972), *Organization and Maintenance of Large Ordered Indexes*, Acta Informatica | B-tree insert with splits, delete with borrow/merge, the height bound, page reads per lookup through a buffer pool. | ✅ `storage_engines/btree.hpp` (`BPlusTree`, `height_formula`, `check_invariants`) |
| [ ] | O'Neil, Cheng, Gawlick & O'Neil (1996), *The Log-Structured Merge-Tree (LSM-Tree)*, Acta Informatica | Buffer writes in memory, merge sorted runs to disk; measure write, read and space amplification of leveled vs size-tiered compaction. | ✅ `storage_engines/lsm.hpp` (`LSMTree`, `Stats`) |
| [ ] | Chang et al. (2006), *Bigtable: A Distributed Storage System for Structured Data*, OSDI | The implementation section: a tablet is a row range that splits as it grows; a tablet server is a commit log + memtable + immutable SSTables with bloom filters + compactions. | ✅ `partitioning/rebalance.hpp` (`RangePartitioner`), `storage_engines/lsm.hpp` |
| [ ] | Pillai et al. (2014), *All File Systems Are Not Created Equal: On the Complexity of Crafting Crash-Consistent Applications*, OSDI | Crash bugs come from missing `fsync`s and from the order of file and directory operations. Verify with a simulated disk that loses unsynced bytes and directory entries, and recovery checked after every crash point. | ✅ `storage_engines/disk.hpp` (`SimDisk`), `storage_engines/storage_check.cpp` |
| [ ] | Athanassoulis et al. (2016), *Designing Access Methods: The RUM Conjecture*, EDBT | You can optimize two of read, update and memory overhead, not all three. Measure all three for a log, an LSM-tree and a B+tree on one workload. | ✅ `storage_engines/compare.hpp` |
| [ ] | Mohan, Haderle, Lindsay, Pirahesh & Schwarz (1992), *ARIES: A Transaction Recovery Method Supporting Fine-Granularity Locking and Partial Rollbacks Using Write-Ahead Logging*, ACM TODS | Steal/no-force with a WAL of before/after images; analysis, redo from the smallest recLSN (made idempotent by the pageLSN test), undo of losers with compensation log records; crashes during recovery. | ✅ `storage_engines/aries.hpp` (`ARIES.recover`, `ARIES._undo`), checked by `recovery_check.cpp` |

### Databases and transactions

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Selinger et al. (1979), *Access Path Selection in a Relational Database Management System*, SIGMOD | Cost-based choice between a sequential scan and an index scan from selectivity estimates, and the join methods; verify page I/O against formulas and that a rule-based planner loses. | ✅ `databases/query_plan.hpp` (`estimate`, `choose_plan`, `cardenas`) |
| [ ] | Berenson, Bernstein, Gray, Melton, O'Neil & O'Neil (1995), *A Critique of ANSI SQL Isolation Levels*, SIGMOD | Phenomena P0–P3, A5A (read skew) and A5B (write skew); snapshot isolation. Reproduce the anomaly-by-level table by running scripted interleavings on six engines. | ✅ `databases/anomalies.hpp` (`matrix`, `documented`) |
| [ ] | Cahill, Röhm & Fekete (2008), *Serializable Isolation for Snapshot Databases*, SIGMOD; Ports & Grittner (2012), *Serializable Snapshot Isolation in PostgreSQL*, VLDB | Track rw-antidependencies (including from range reads) and abort a pivot with an incoming and an outgoing edge; verify zero non-serializable histories against the serial-order oracle. Then Cahill's commit-order refinement. | ✅ `databases/mvcc.hpp` (`MVCCStore`, SERIALIZABLE); 🛠 `databases/` exercise 4 |
| [ ] | Gray & Lamport (2006), *Consensus on Transaction Commit*, ACM TODS | Two-phase commit blocks when the coordinator dies after prepare; Paxos Commit replaces the coordinator's single decision with a replicated one. | ✅ `consensus/two_pc.hpp` (`blocking_demo`); 🛠 `consensus/` exercise 8 |
| [ ] | Garcia-Molina & Salem (1987), *Sagas*, SIGMOD | A long transaction as steps with compensations; with lost messages and orchestrator crashes, every saga ends fully committed or fully compensated. | ✅ `architecture/saga.hpp` (`Orchestrator`, `check_invariants`) |
| [ ] | Peng & Dabek (2010), *Large-scale Incremental Processing Using Distributed Transactions and Notifications* (Percolator), OSDI | Snapshot isolation on top of a key-value store: a timestamp oracle, a primary lock per transaction, secondary locks pointing to it, lazy cleanup of a crashed client's locks. Check it allows write skew but never a lost update. | 🛠 your addition to `databases/` (reuse the oracle in `scheduler.hpp`) |
| [ ] | Thomson et al. (2012), *Calvin: Fast Distributed Transactions for Partitioned Database Systems*, SIGMOD | Agree on the order of transaction inputs first, then execute deterministically everywhere: no 2PC. Order inputs with a Raft log and check that all replicas reach the same state. | 🛠 your addition to `consensus/` (on top of `raft.hpp`) |

### Caching

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Belady (1966), *A Study of Replacement Algorithms for a Virtual-Storage Computer*, IBM Systems Journal | The optimal offline policy (evict the key used furthest in the future): the ceiling every online policy is measured against; check it against exhaustive search on tiny traces. | ✅ `caching/policies.hpp` (`Belady`) |
| [ ] | Megiddo & Modha (2003), *ARC: A Self-Tuning, Low Overhead Replacement Cache*, USENIX FAST | Recency and frequency lists with ghost lists that move the target split; scan resistance compared with LRU. | ✅ `caching/policies.hpp` (`ARC`) |
| [ ] | Einziger, Friedman & Manes (2017), *TinyLFU: A Highly Efficient Cache Admission Policy*, ACM Transactions on Storage | Admission by a count-min frequency sketch with periodic halving, behind a small LRU window (W-TinyLFU); then add the doorkeeper bloom filter. | ✅ `caching/policies.hpp` (`WTinyLFU`); 🛠 `caching/` exercise 5 |
| [ ] | Yang, Zhang, Qiu, Yue & Vinayak (2023), *FIFO Queues are All You Need for Cache Eviction* (S3-FIFO), SOSP | A small FIFO (10%), a main FIFO and a ghost queue: one-hit wonders leave quickly. Compare its hit ratio with LRU and W-TinyLFU on Zipf and scan-polluted traces. | ✅ `caching/policies.hpp` (`S3FIFO`) |
| [ ] | Vattani, Chierichetti & Lowenstein (2015), *Optimal Probabilistic Cache Stampede Prevention*, VLDB | XFetch: recompute early when `now - delta * beta * ln(rand()) >= expiry`. Here `delta` is the time one recomputation takes, `rand()` is uniform between 0 and 1, so `-ln(rand())` is a random waiting time with mean 1, and `beta` (normally 1) sets how early to start. Verify recomputations per expiry and lead time against the closed form. | ✅ `caching/stampede.hpp` (`simulate` with `xfetch`, `expected_xfetch`) |
| [ ] | Nishtala et al. (2013), *Scaling Memcache at Facebook*, USENIX NSDI | Leases: the token that stops a stale set after a delete and limits refills of a hot key. Prove with every interleaving that cache-aside can go stale and leases cannot. | ✅ `caching/races.hpp` (`explore`), `caching/stampede.hpp` (`singleflight`) |
| [ ] | Bronson et al. (2013), *TAO: Facebook's Distributed Data Store for the Social Graph*, USENIX ATC | Objects and associations; a follower cache tier that forwards writes to a leader tier per shard, which writes through to the database and invalidates followers. Check read-after-write for the writer under random interleavings. | 🛠 your addition to `caching/` (in the style of `races.hpp`) |

### Partitioning and replication

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Karger et al. (1997), *Consistent Hashing and Random Trees: Distributed Caching Protocols for Relieving Hot Spots on the World Wide Web*, STOC | The ring: adding a node moves about $1/n$ of the keys; virtual nodes shrink the load imbalance; exact ownership vs the theory. | ✅ `partitioning/hashing.hpp` (`HashRing`, `fraction_moved`, `ring_share_cv_theory`) |
| [ ] | Thaler & Ravishankar (1998), *Using Name-Based Mappings to Increase Hit Rates*, IEEE/ACM Transactions on Networking | Rendezvous (highest random weight) hashing: no ring, minimal movement, weights, top-r replica sets. | ✅ `partitioning/hashing.hpp` (`Rendezvous`) |
| [ ] | Lamping & Veach (2014), *A Fast, Minimal Memory, Consistent Hash Algorithm*, arXiv | Jump consistent hash in a few lines, $O(\ln n)$ time for $n$ buckets and no memory. When bucket $i$ is added, a key moves to it with chance $1/i$, so it moves only $1/2 + 1/3 + \dots + 1/n \approx \ln n$ times on average (6.5 times for 1,000 buckets), and the code jumps from move to move. Verify uniformity and minimal movement when buckets are added at the end. | ✅ `partitioning/hashing.hpp` (`jump_hash`) |
| [ ] | Eisenbud et al. (2016), *Maglev: A Fast and Reliable Software Network Load Balancer*, NSDI | Lookup-table population from per-backend permutations (prime table size): near-perfect balance, small disruption when a backend leaves. | ✅ `partitioning/hashing.hpp` (`Maglev`), `networking/lb.hpp` (`maglev_table`) |
| [ ] | Mirrokni, Thorup & Zadimoghaddam (2018), *Consistent Hashing with Bounded Loads*, SODA | Cap every node at $\lceil (1+\varepsilon) \cdot \text{mean} \rceil$ keys and let further keys walk on; verify that no node passes this cap, and measure the extra movement. (The cap is rounded up, so max/mean can be a little above $1+\varepsilon$: with mean 1.5 and $\varepsilon = 0.25$ a node may hold 2 keys, 1.33 times the mean.) | ✅ `networking/lb.hpp` (`BoundedLoadHash`); 🛠 `partitioning/` exercise 4 (on the ring) |
| [ ] | DeCandia et al. (2007), *Dynamo: Amazon's Highly Available Key-value Store*, SOSP | The system-architecture section: preference lists on a ring, N/R/W, vector-clock siblings, sloppy quorum + hinted handoff, read repair, Merkle-tree anti-entropy. Then the same-coordinator lost update and its fix. | ✅ `replication/leaderless.hpp` (`Cluster`), `replication/merkle.hpp`; 🛠 `replication/` exercise 5 |
| [ ] | Lakshman & Malik (2010), *Cassandra: A Decentralized Structured Storage System*, ACM SIGOPS Operating Systems Review | Failure detection: the $\Phi$ accrual detector Cassandra adopted (introduced by Hayashibara et al., SRDS 2004) outputs a suspicion level from heartbeat inter-arrival times instead of a boolean; measure detection time vs false suspicions as the threshold moves. | ✅ `replication/membership.hpp` (`PhiAccrual`); 🛠 wire it into `leaderless.hpp` |
| [ ] | Bailis, Venkataraman, Franklin, Hellerstein & Stoica (2012), *Probabilistically Bounded Staleness for Practical Partial Quorums*, VLDB | The WARS model: the probability that a read $t$ ms after a commit sees it, for each N, R, W; simulation vs closed form. | ✅ `replication/leaderless.hpp` (`pbs_consistency`, `pbs_no_propagation_closed_form`) |
| [ ] | Shapiro, Preguiça, Baquero & Zawirski (2011), *Conflict-free Replicated Data Types*, SSS | State-based CRDTs: merge is commutative, associative and idempotent. G-Counter, PN-Counter, LWW and MV registers, OR-Set; convergence under random gossip; a non-idempotent merge as the negative control. | ✅ `replication/crdt.hpp` |
| [ ] | Das, Gupta & Motivala (2002), *SWIM: Scalable Weakly-consistent Infection-style Process Group Membership Protocol*, IEEE DSN | Ping, ping-req through k members, suspicion with incarnation numbers, piggybacked infection-style dissemination: constant load per member and detection time independent of group size. | ✅ `replication/membership.hpp` (`Swim`) |
| [ ] | Hayashibara, Défago, Yared & Katayama (2004), *The φ Accrual Failure Detector*, IEEE SRDS | φ = −log₁₀ P(a heartbeat this late) from the inter-arrival distribution (φ = 1: 1 in 10 heartbeats of a healthy node is this late; φ = 8: 1 in 100 million); one threshold trades detection time against false suspicions. | ✅ `replication/membership.hpp` (`PhiAccrual`) |

### Consensus and coordination

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Lamport (2001), *Paxos Made Simple*, ACM SIGACT News | Single-decree Paxos (prepare/promise, accept/accepted) on a lossy, reordering network; fuzz it and check that at most one value is ever chosen. Then compare messages per decision and leader handling with Raft. | 🛠 your addition to `consensus/` (reuse `Sim` and `Network` from `raft.hpp`) |
| [ ] | Ongaro & Ousterhout (2014), *In Search of an Understandable Consensus Algorithm*, USENIX ATC | Figure 2 rule by rule; the election restriction and committing only entries of the current term (section 5.4) with the Figure 8 scenario; then membership changes and PreVote. | ✅ `consensus/raft.hpp` (`RaftNode`, `figure8_scenario`); 🛠 `consensus/` exercises 5–6 |
| [ ] | Burrows (2006), *The Chubby Lock Service for Loosely-Coupled Distributed Systems*, OSDI | Locks are leases; a paused holder can act after expiry, so the lock service hands out sequencers that the protected resource checks. Show the lost update without fencing and its disappearance with it. | ✅ `consensus/lock.hpp` (`LockService`, `Storage`, `simulate`) |
| [ ] | Hunt, Konar, Junqueira & Reed (2010), *ZooKeeper: Wait-free Coordination for Internet-scale Systems*, USENIX ATC | The lock recipe with ephemeral sequential nodes, where each waiter watches only its predecessor (no herd effect); use the node's sequence number as a fencing token. | 🛠 your addition to `consensus/` (fence with `lock.hpp`'s `Storage`) |
| [ ] | Corbett et al. (2012), *Spanner: Google's Globally-Distributed Database*, OSDI | TrueTime returns an interval $[\text{earliest}, \text{latest}]$; commit wait holds a commit until its timestamp is certainly in the past. Check external consistency on skewed clocks, and that removing commit wait breaks it. | 🛠 your addition to `replication/clocks.hpp` |

### Messaging and streaming

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Kreps, Narkhede & Rao (2011), *Kafka: a Distributed Messaging System for Log Processing*, NetDB | A partitioned append-only log with segment files and an offset index; consumers own their offsets; consumer groups own partitions. Then replication (ISR, high watermark) from the Kafka documentation and KIPs. | ✅ `messaging/log_broker.hpp` (`PartitionLog`, `ReplicatedPartition`), `messaging/consumer_group.hpp` |
| [ ] | Dean & Ghemawat (2004), *MapReduce: Simplified Data Processing on Large Clusters*, OSDI | Map, partition, sort, combine, merge, reduce; re-execution after worker death; backup tasks for stragglers (the paper's sort ran 44% longer without them: reproduce the effect with the makespan simulation). | ✅ `stream_processing/mapreduce.hpp` (`run_job`, `simulate_makespan`) |
| [ ] | Chandy & Lamport (1985), *Distributed Snapshots: Determining Global States of Distributed Systems*, ACM TOCS | The marker algorithm on FIFO channels, and why a consistent cut must record in-flight messages. Map it onto checkpoint barriers. | ✅ `stream_processing/checkpoint.hpp` (aligned barriers) |
| [ ] | Akidau et al. (2013), *MillWheel: Fault-Tolerant Stream Processing at Internet Scale*, VLDB | Low watermarks (a bound on the event times still to come) and exactly-once processing by deduplicating records with unique IDs. | ✅ `stream_processing/stream.hpp` (`WindowOperator` watermark), `stream_processing/checkpoint.hpp` (idempotent sink) |
| [ ] | Akidau et al. (2015), *The Dataflow Model*, VLDB | What / where / when / how: event-time windows (fixed, sliding, sessions), triggers (early, on-time, late), allowed lateness, accumulation modes. Then retracting mode. | ✅ `stream_processing/stream.hpp` (`WindowOperator`, `SessionWindows`); 🛠 `stream_processing/` exercise 8 |
| [ ] | Carbone et al. (2015), *Lightweight Asynchronous Snapshots for Distributed Dataflows*, arXiv | Asynchronous barrier snapshotting: barriers aligned at each operator, state snapshot, replay from source offsets; exactly-once under a crash at any step. Then unaligned checkpoints. | ✅ `stream_processing/checkpoint.hpp` (`Pipeline`, `exactly_once`); 🛠 `stream_processing/` exercise 6 |
| [ ] | Armbrust et al. (2020), *Delta Lake: High-Performance ACID Table Storage over Cloud Object Stores*, PVLDB | A log of add/remove actions committed with put-if-absent; optimistic concurrency with conflict checks; checkpoints, time travel, compaction and min/max data skipping. | ✅ `stream_processing/lakehouse.hpp` (`DeltaTable`, `Transaction.commit`, `run_concurrent`) |

### Reliability and operations

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Mitzenmacher (2001), *The Power of Two Choices in Randomized Load Balancing*, IEEE TPDS | Throw $n$ balls into $n$ bins. If each ball goes to one random bin, the fullest bin holds about $\ln n / \ln \ln n$ balls; if it goes to the emptier of two random bins, only $\ln \ln n / \ln 2 + O(1)$. With a million balls a simulation gives 8–9 against 4 (the formulas keep only the leading term: 5.3 and 3.8). Then P2C as a load balancer next to a slow backend. | ✅ `networking/lb_sim.hpp` (`balls_into_bins`, `theory_d_choice`), `networking/lb.hpp` (`PowerOfTwoChoices`) |
| [ ] | Dean & Barroso (2013), *The Tail at Scale*, CACM | Fan-out amplification $1-(1-p)^n$ (1% slow leaves at fan-out 100: 63% of requests are slow); hedged requests (the paper: 99.9th percentile from 1,800 ms to 74 ms for 2% more requests) and why hedging needs a budget. | ✅ `estimation/tail.hpp` (`p_any_slow`, `hedged_sim`, `cluster_sim`), `reliability/resilience.hpp` (`simulate_hedging`) |
| [ ] | Maurer (2015), *Fail at Scale*, ACM Queue | Controlled delay and adaptive LIFO for overloaded queues: serve the newest request when the queue is long, because the oldest has probably timed out already. Then CoDel itself. | ✅ `reliability/metastable.hpp` (`lifo` mitigation); 🛠 `reliability/` exercise 5 |
| [ ] | Bronson, Aghayev, Charapko & Zhu (2021), *Metastable Failures in Distributed Systems*, HotOS | A trigger pushes the system into a state its own retries sustain after the trigger is gone; reproduce zero goodput after a 10-s spike and the mitigations that recover (no retries, retry budgets, shedding, LIFO). | ✅ `reliability/metastable.hpp` (`simulate_overload`, `goodput_curve`) |
| [ ] | Cidon et al. (2013), *Copysets: Reducing the Frequency of Data Loss in Cloud Storage*, USENIX ATC | With random 3-way placement in a large cluster, a simultaneous failure of 1% of nodes almost surely loses some data; copysets trade the frequency of loss for the size of each loss. Verify both formulas against simulation. | ✅ `estimation/availability.hpp` (`p_loss_copysets`), `blob_storage/durability.hpp` (`simultaneous_loss_prob`) |

### Observability

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Sigelman et al. (2010), *Dapper, a Large-Scale Distributed Systems Tracing Infrastructure*, Google Technical Report | Trace and span IDs propagated in request headers, spans reassembled into a tree, sampling; then the critical path and tail-based sampling. | ✅ `observability/tracing.hpp` (`execute`, `critical_path`, `head_sample`, `tail_sample`) |
| [ ] | Pelkonen et al. (2015), *Gorilla: A Fast, Scalable, In-Memory Time Series Database*, VLDB | Delta-of-delta timestamps and XOR-encoded floats; compare bytes per point with the paper's average of 1.37 and decode bit-exactly. | ✅ `observability/gorilla.hpp` (`encode`, `decode`, `bits_per_point`) |
| [ ] | Masson, Rim & Lee (2019), *DDSketch: A Fast and Fully-Mergeable Quantile Sketch with Relative-Error Guarantees*, VLDB | Log-spaced buckets with relative error $\le \alpha$, exact merges, bucket collapsing; compare with fixed-bucket histograms and the average-of-percentiles mistake. | ✅ `observability/sketches.hpp` (`DDSketch`, `average_of_quantiles`) |
| [ ] | Zhang, Ramanathan, Raj, Parwal, Sherwood & Chabbi (2022), *CRISP: Critical Path Analysis of Large-Scale Microservice Architectures*, USENIX ATC | Critical path of one trace: walk back from the root's end, follow the child that finished last, then the latest child that ended before it started; segment lengths sum to the root's duration and match a brute-force longest path. Then CRISP's real contribution: aggregate critical-path time per operation over many traces and rank what to optimize. | ✅ `observability/tracing.hpp` (`critical_path`, `longest_path_bruteforce`); 🛠 your addition to `observability/` (aggregate critical-path share per service over `simulate_traces`, compared with ranking by mean span duration) |
| [ ] | Deng, Xu, Kohavi & Walker (2013), *Improving the Sensitivity of Online Controlled Experiments by Utilizing Pre-Experiment Data*, WSDM | CUPED: subtract θ·(pre-period covariate − its mean), where θ = covariance of metric and covariate / variance of the covariate. The variance falls to 1 − ρ² of its old value (ρ = their correlation; ρ = 0.5 removes 25%), and the estimate stays unbiased. | ✅ `observability/experiments.hpp` (`cuped_estimate`, `cuped_experiments`) |
| [ ] | Fabijan et al. (2019), *Diagnosing Sample Ratio Mismatch in Online Controlled Experiments: A Taxonomy and Rules of Thumb for Practitioners*, KDD | The SRM chi-square test, and why a mismatch invalidates the result instead of adjusting it. | ✅ `observability/experiments.hpp` (`srm_test`, `srm_scenario`) |

### Security

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Pang et al. (2019), *Zanzibar: Google's Consistent, Global Authorization System*, USENIX ATC | Relation tuples, userset rewrites (union, intersection, exclusion, tuple-to-userset), Check and Expand at a snapshot, and zookies against the new-enemy problem; check Check against a brute-force least fixpoint and show stale snapshots without zookies admitting a removed user. | ✅ `security/zanzibar.hpp` (`Zanzibar.check`, `expand`, `brute_force`, `LeopardIndex`, `new_enemy_simulation`); 🛠 `security/` exercise 7 (reverse index) |
| [ ] | Ward & Beyer (2014), *BeyondCorp: A New Approach to Enterprise Security*, ;login: (USENIX) | Reading: access decided per request from user identity, device inventory and device state, never from network location; read it with `security/` section 6 and case study 18.2. Then make it testable: a policy function behind an access proxy, with a check that no request is admitted on network location alone. | 🛠 your addition to `security/` (an access-proxy policy check) |
| [ ] | Laurie, Langley & Kasper (2013), *Certificate Transparency*, RFC 6962; Laurie, Messeri & Stradling (2021), *Certificate Transparency Version 2.0*, RFC 9162 | Merkle Tree Hash with domain separation (0x00 leaves, 0x01 nodes), audit (inclusion) and consistency proofs, verified with RFC 9162's algorithms for every $m \le n$; dropping domain separation as the negative control (second preimage). | ✅ `security/audit_log.hpp` (`MerkleLog.inclusion_proof`, `consistency_proof`, `verify_inclusion`, `verify_consistency`, `second_preimage_demo`); 🛠 `security/` exercise 8 (signed tree heads and a monitor) |

### Probabilistic structures

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Bloom (1970), *Space/Time Trade-offs in Hash Coding with Allowable Errors*, CACM; Kirsch & Mitzenmacher (2006), *Less Hashing, Same Performance: Building a Better Bloom Filter*, ESA | With $n$ keys, $m$ bits and $k$ hashes, a bit is still 0 with chance $(1-1/m)^{kn} \approx e^{-kn/m}$. A false positive needs $k$ ones, so the false-positive rate is $\approx (1-e^{-kn/m})^k$ (10 bits/key, $k = 7$: about 0.8%), and the best $k$ is $(m/n) \ln 2$; $k$ positions from two hashes; one hash for all $k$ as the negative control. | ✅ `probabilistic/bloom.hpp` (`BloomFilter`), `probabilistic/hashing.hpp` (`kirsch_mitzenmacher`) |
| [ ] | Fan, Andersen, Kaminsky & Mitzenmacher (2014), *Cuckoo Filter: Practically Better Than Bloom*, CoNEXT | Partial-key cuckoo hashing with fingerprints in 4-slot buckets: deletes, about 95% occupancy, and the hazard of deleting a key that was never inserted. | ✅ `probabilistic/cuckoo.hpp` (`CuckooFilter`) |
| [ ] | Cormode & Muthukrishnan (2005), *An Improved Data Stream Summary: The Count-Min Sketch and its Applications*, Journal of Algorithms | Width $e/\varepsilon$, depth $d = \ln(1/\delta)$: after $N$ items, a count is at most $\varepsilon N$ too high with probability at least $1-\delta$. Why: one row is off by more than that with chance at most $1/e$ (Markov's inequality), and all $d$ rows are with chance at most $e^{-d} = \delta$. Conservative update; merge. | ✅ `probabilistic/cms.hpp` (`CountMinSketch`) |
| [ ] | Metwally, Agrawal & El Abbadi (2005), *Efficient Computation of Frequent and Top-k Elements in Data Streams*, ICDT | Space-Saving: $m$ counters, a newcomer inherits the minimum + 1, a per-item error bound; guaranteed top-k when the bounds separate. | ✅ `probabilistic/heavy_hitters.hpp` (`SpaceSaving`), `partitioning/hotkeys.hpp` |
| [ ] | Flajolet, Fusy, Gandouet & Meunier (2007), *HyperLogLog: the analysis of a near-optimal cardinality estimation algorithm*, AofA | Registers of the maximum leading-zero rank, harmonic mean, small-range correction (linear counting), standard error $1.04/\sqrt{m}$ for $m$ registers (16,384 registers, 12 KB: 0.8%), merge = register-wise max. | ✅ `probabilistic/hll.hpp` (`HyperLogLog`) |
| [ ] | Heule, Nunkesser & Hall (2013), *HyperLogLog in Practice: Algorithmic Engineering of a State of The Art Cardinality Estimation Algorithm*, EDBT | 64-bit hashes (no large-range correction), a sparse representation for small sets, then higher precision while sparse. | ✅ `probabilistic/hll.hpp` (sparse mode); 🛠 `probabilistic/` exercise 7 |
| [ ] | Vitter (1985), *Random Sampling with a Reservoir*, ACM TOMS | Algorithm R: a uniform sample of $k$ from a stream of unknown length; verify inclusion probabilities $k/n$ with a chi-square test, and a biased reservoir as the negative control. | ✅ `probabilistic/sampling.hpp` (`reservoir_sample`, `inclusion_counts`, `biased_sample`) |
| [ ] | Broder (1997), *On the Resemblance and Containment of Documents*, SEQUENCES | MinHash: $P[\min h(A) = \min h(B)] = J(A, B)$, the Jaccard similarity (shared items / all distinct items). Then banding into an LSH index: with $b$ bands of $r$ hashes, two sets of similarity $s$ agree on one whole band with chance $s^r$ and on at least one band with chance $1-(1-s^r)^b$. This S-curve is steep: $b = 20$ and $r = 5$ find 99.96% of the pairs with $s = 0.8$ but only 4.7% of those with $s = 0.3$. | ✅ `probabilistic/minhash.hpp` (`MinHash`, `LSHIndex`, `candidate_probability`) |
| [ ] | Charikar (2002), *Similarity Estimation Techniques from Rounding Algorithms*, STOC; Manku, Jain & Das Sarma (2007), *Detecting Near-Duplicates for Web Crawling*, WWW | SimHash fingerprints whose Hamming distance tracks cosine similarity; then the permuted-table index that finds every fingerprint within distance 3. | ✅ `probabilistic/minhash.hpp` (`simhash`, `hamming`); 🛠 `probabilistic/` exercise 8 |

### Search and geo

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Brin & Page (1998), *The Anatomy of a Large-Scale Hypertextual Web Search Engine*, WWW7 | PageRank by power iteration with damping 0.85 and dangling nodes; check against an exact linear solve on small graphs and measure iterations to converge. | 🛠 your addition to `search_geo/` |
| [ ] | Robertson & Zaragoza (2009), *The Probabilistic Relevance Framework: BM25 and Beyond*, Foundations and Trends in Information Retrieval | BM25 term saturation ($k_1$) and length normalization ($b$); local vs global IDF across shards. | ✅ `search_geo/inverted_index.hpp` (`bm25_term`), `search_geo/distributed_search.hpp` (`global_stats`) |
| [ ] | Broder, Carmel, Herscovici, Soffer & Zien (2003), *Efficient Query Evaluation using a Two-Level Retrieval Process*, CIKM | WAND: per-term score upper bounds let you skip documents that cannot enter the top k; verify identical results to exhaustive scoring. Then block-max WAND. | ✅ `search_geo/inverted_index.hpp` (`InvertedIndex.top_k_wand`); 🛠 `search_geo/` exercise 5 |
| [ ] | Finkel & Bentley (1974), *Quad Trees: A Data Structure for Retrieval on Composite Keys*, Acta Informatica | Split a cell into four on overflow; range and radius queries, best-first k-nearest; compare points examined with a geohash 3x3 search on clustered points. | ✅ `search_geo/quadtree.hpp` (`QuadTree`) |
| [ ] | Malkov & Yashunin (2018), *Efficient and Robust Approximate Nearest Neighbor Search Using Hierarchical Navigable Small World Graphs*, IEEE TPAMI | Layer assignment with mL = 1/ln M (M = links per node; each layer then keeps about one node in M of the layer below), greedy descent then beam search with `ef`, the neighbour-selection heuristic; recall@k vs `ef` against brute force. | ✅ `search_geo/vector_search.hpp` (`HNSW`), checked by `vector_check.cpp` |
| [ ] | Jégou, Douze & Schmid (2011), *Product Quantization for Nearest Neighbor Search*, IEEE TPAMI | Split each vector into sub-vectors, quantize each with its own codebook, compute distances from lookup tables; IVF to prune the scan. | ✅ `search_geo/vector_search.hpp` (`IVF`); 🛠 PQ codes: `search_geo/` exercise 11 |

### Blob storage

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Reed & Solomon (1960), *Polynomial Codes over Certain Finite Fields*, Journal of SIAM | Arithmetic in GF(256), a systematic Cauchy or Vandermonde generator, decoding from any $k$ of $n$ shards; verify every loss pattern of RS(4,2), RS(6,3) and RS(10,4). | ✅ `blob_storage/gf256.hpp`, `blob_storage/reed_solomon.hpp` (`ReedSolomon`) |
| [ ] | Huang et al. (2012), *Erasure Coding in Windows Azure Storage*, USENIX ATC | Local Reconstruction Codes: LRC(12,2,2) at 1.33x overhead repairs a single loss from 6 shards instead of 12; count the recoverable 4-loss patterns. | ✅ `blob_storage/reed_solomon.hpp` (`LRC`, `local_repair`); 🛠 `blob_storage/` exercise 4 |
| [ ] | Ghemawat, Gobioff & Leung (2003), *The Google File System*, SOSP | A single metadata master, 64 MB chunks on chunkservers, 3 replicas, a lease that makes one replica the primary for mutations, re-replication ordered by how many replicas a chunk has lost. Check that no acknowledged append is lost when a chunkserver dies. | 🛠 your addition to `blob_storage/` |
| [ ] | Beaver, Kumar, Li, Sobel & Vajgel (2010), *Finding a Needle in Haystack: Facebook's Photo Storage*, OSDI | Pack small objects into append-only volumes with an in-memory index, so a read costs one disk operation; deletes as flags, then compaction. | 🛠 `blob_storage/` exercise 5 |
| [ ] | Muralidhar et al. (2014), *f4: Facebook's Warm BLOB Storage System*, OSDI | RS(10,4) within a cell (1.4x), plus the XOR of two regions' blocks stored in a third (1.4 x 1.5 = 2.1x effective replication). Verify all 1,001 four-loss patterns of RS(10,4); add the cross-region XOR. | ✅ `blob_storage/reed_solomon.hpp`; 🛠 your addition (XOR geo-replication) |
| [ ] | Xia et al. (2016), *FastCDC: a Fast and Efficient Content-Defined Chunking Approach for Data Deduplication*, USENIX ATC | Gear rolling hash, cut-point skipping, normalized chunking; an insert shifts only nearby chunk boundaries, unlike fixed-size chunks. | ✅ `blob_storage/chunking.hpp` (`fastcdc_chunks`, `dedup_stats`) |

### Architecture

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Verbitski et al. (2017), *Amazon Aurora: Design Considerations for High Throughput Cloud-Native Relational Databases*, SIGMOD | "The log is the database": ship only redo records to storage. Verify the quorum design: 6 copies over 3 AZs, write quorum 4/6 and read quorum 3/6; writes survive losing an AZ, reads survive an AZ plus one more node. | ✅ `estimation/availability.hpp` (`k_of_n`, `brute_force`) |
| [ ] | Elhemali et al. (2022), *Amazon DynamoDB: A Scalable, Predictably Performant, and Fully Managed NoSQL Database Service*, USENIX ATC | Partitions that split for consumption, not only for size; admission control with token buckets. Implement load-based splitting and show where a single hot key defeats it. | 🛠 `partitioning/` exercise 8 |
| [ ] | Bornholt et al. (2021), *Using Lightweight Formal Methods to Validate a Key-Value Storage Node in Amazon S3*, SOSP | The method, not the store: executable reference models, property-based tests over random operation sequences, crash-consistency checks at every crash point. Compare with how this repo checks its engines. | ✅ `storage_engines/storage_check.cpp` (engines vs `std::map`, simulated power cuts) |
| [ ] | Verma et al. (2015), *Large-scale Cluster Management at Google with Borg*, EuroSys | Cells, priorities and quota, bin-packing; the cell-compaction method (the smallest cell a workload still fits in) to compare scheduling policies. | 🛠 your addition to `principal/capacity.hpp` |

### ML systems

The ML-systems mechanisms are built in the companion [ML repo](https://github.com/aman1117/ml) (✅
there means re-derive it from the paper and compare with that code); the 🛠 rows add the
recommendation-side pieces to this repo. The design context is in
[`24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md),
[`29-recommendation-system.md`](../interviews/29-recommendation-system.md),
[`31-ml-training-platform.md`](../interviews/31-ml-training-platform.md) and
[`33-vector-search-rag.md`](../interviews/33-vector-search-rag.md).

| Done | Paper | What to implement / verify | Where |
|------|-------|----------------------------|-------|
| [ ] | Yu, Jeong, Kim, Kim & Chun (2022), *Orca: A Distributed Serving System for Transformer-Based Generative Models*, OSDI | Iteration-level scheduling: re-form the batch after every decoding step so finished sequences leave and queued ones join; selective batching (batch the token-wise layers, run attention per sequence). Verify that continuous batching emits exactly the tokens of one-at-a-time generation, then measure throughput and queueing delay against static batching. | ✅ [ML repo `serving/`](https://github.com/aman1117/ml/tree/main/serving): [`batching.hpp`](https://github.com/aman1117/ml/blob/main/serving/batching.hpp) (`ContinuousBatcher`, `replay`), checked by [`serving_check`](https://github.com/aman1117/ml/blob/main/serving/serving_check.cpp); context [`24`](../interviews/24-llm-serving-platform.md) |
| [ ] | Kwon et al. (2023), *Efficient Memory Management for Large Language Model Serving with PagedAttention*, SOSP | The KV cache in fixed-size blocks with per-sequence block tables and a free list, so waste is at most one partly filled block per sequence. Verify that paged reads equal a contiguous cache, and measure KV-memory utilization against reserving the maximum length per request (the paper measured 20.4–38.2% for existing systems). | ✅ [ML repo `serving/`](https://github.com/aman1117/ml/tree/main/serving): [`batching.hpp`](https://github.com/aman1117/ml/blob/main/serving/batching.hpp) (`PagedKVCache`) |
| [ ] | Leviathan, Kalman & Matias (2023), *Fast Inference from Transformers via Speculative Decoding*, ICML | A draft model proposes $\gamma$ tokens, the target scores them in one pass. With $p$ and $q$ the probabilities of a token under target and draft, accept it with probability $\min(1, p/q)$, else resample from the normalized $\max(0, p - q)$. A token then comes out with probability $\min(p, q) + \max(0, p - q) = p$, so the output distribution is exactly the target's. Verify it with a chi-square test and the expected tokens per target call, $1 + \alpha + \dots + \alpha^\gamma = (1 - \alpha^{\gamma+1})/(1 - \alpha)$, where $\alpha$ is the chance that a draft token is accepted ($\alpha = 0.8$, $\gamma = 4$: 3.36 tokens). | ✅ [ML repo `serving/`](https://github.com/aman1117/ml/tree/main/serving): [`speculative.hpp`](https://github.com/aman1117/ml/blob/main/serving/speculative.hpp) (`accept_reject`, `distribution_test`, `expected_tokens`) |
| [ ] | Rajbhandari, Rasley, Ruwase & He (2020), *ZeRO: Memory Optimizations Toward Training Trillion Parameter Models*, SC | Shard optimizer states, then gradients, then parameters across $N_d$ data-parallel ranks: model states per GPU fall from $16\Psi$ bytes to $4\Psi + 12\Psi/N_d$, $2\Psi + 14\Psi/N_d$ and $16\Psi/N_d$. ($\Psi$ = number of parameters; for each one, mixed-precision Adam needs 2 + 2 bytes for the 16-bit weight and gradient and 12 for a 32-bit weight copy, momentum and variance: 112 GB for 7 billion parameters.) Verify the formulas and that sharded steps match unsharded ones. | ✅ [ML repo `distributed/`](https://github.com/aman1117/ml/tree/main/distributed): [`memory.hpp`](https://github.com/aman1117/ml/blob/main/distributed/memory.hpp) (`zero_bytes_per_gpu`), [`parallel_training.hpp`](https://github.com/aman1117/ml/blob/main/distributed/parallel_training.hpp) (`ZeroSimulator`), [`equivalence_check`](https://github.com/aman1117/ml/blob/main/distributed/equivalence_check.cpp); context [`31`](../interviews/31-ml-training-platform.md) |
| [ ] | Shoeybi, Patwary, Puri, LeGresley, Casper & Catanzaro (2019), *Megatron-LM: Training Multi-Billion Parameter Language Models Using Model Parallelism*, arXiv | Tensor parallelism: split the MLP's first matrix by columns and the second by rows, attention by heads, so each layer needs two all-reduces forward and two backward. Verify outputs and gradients equal the unsplit layer, and count the bytes each all-reduce moves. | ✅ [ML repo `distributed/`](https://github.com/aman1117/ml/tree/main/distributed): [`parallel_training.hpp`](https://github.com/aman1117/ml/blob/main/distributed/parallel_training.hpp) (`tp_mlp`, `tp_attention`), [`equivalence_check`](https://github.com/aman1117/ml/blob/main/distributed/equivalence_check.cpp) |
| [ ] | Huang et al. (2019), *GPipe: Efficient Training of Giant Neural Networks using Pipeline Parallelism*, NeurIPS; Narayanan et al. (2021), *Efficient Large-Scale Language Model Training on GPU Clusters Using Megatron-LM*, SC | Pipeline parallelism: $m$ micro-batches need $m+p-1$ time slots to pass $p$ stages, and each stage works in only $m$ of them, which leaves a bubble of $(p-1)/(m+p-1)$ of the step ($p = 4$, $m = 8$: 27% idle); the 1F1B schedule bounds in-flight activations to about $p$ micro-batches; tensor, pipeline and data parallelism composed on a real cluster. Verify the bubble by simulation for both schedules. | ✅ [ML repo `distributed/`](https://github.com/aman1117/ml/tree/main/distributed): [`parallel_training.hpp`](https://github.com/aman1117/ml/blob/main/distributed/parallel_training.hpp) (`schedule_gpipe`, `schedule_1f1b`, `simulate_schedule`) |
| [ ] | Lewis et al. (2020), *Retrieval-Augmented Generation for Knowledge-Intensive NLP Tasks*, NeurIPS | Retrieve top-k passages, condition generation on them; RAG-Sequence marginalizes the answer over the retrieved documents. Verify the pipeline end to end: retrieval recall@k and nDCG, then answer exact match, F1 and faithfulness, and how answer quality tracks retrieval recall. | ✅ [ML repo `rag/`](https://github.com/aman1117/ml/tree/main/rag): [`rag_pipeline.hpp`](https://github.com/aman1117/ml/blob/main/rag/rag_pipeline.hpp) (`RAG`, `evaluate`), [`retrieval_eval.hpp`](https://github.com/aman1117/ml/blob/main/rag/retrieval_eval.hpp); 🛠 add RAG-Sequence scoring, $p(y \mid x) \approx \sum_z p(z \mid x) \cdot p(y \mid x, z)$ over the top-k (question $x$, answer $y$, passage $z$: the average of the answer's probabilities, weighted by how relevant each passage is), as an answer-ranking mode; context [`33`](../interviews/33-vector-search-rag.md) |
| [ ] | Covington, Adams & Sargin (2016), *Deep Neural Networks for YouTube Recommendations*, RecSys | Two stages: candidate generation as extreme multiclass classification (a softmax over videos trained with sampled negatives) served by nearest-neighbour search in the embedding space, then a richer ranking network; the "example age" feature for freshness; weighted logistic regression to rank by expected watch time. Verify the funnel: recall of approximate candidates against the exact top-k. | 🛠 your addition to `search_geo/`: unit-normalized user and item vectors from a toy factorization (so L2 order equals dot-product order: $\lVert u - v \rVert^2 = 2 - 2 u \cdot v$ for unit vectors), `HNSW` from `search_geo/vector_search.hpp` as candidate generator, recall@100 against `brute_force_knn` as the check; context [`29`](../interviews/29-recommendation-system.md) |
| [ ] | Naumov et al. (2019), *Deep Learning Recommendation Model for Personalization and Recommendation Systems*, arXiv | Embedding tables for sparse features, a bottom MLP for dense ones, pairwise dot-product interactions, a top MLP; embeddings model-parallel (all-to-all), MLPs data-parallel. Verify the sizing: table bytes = rows × dimension × bytes per value dominate the model, and the all-to-all moves batch × tables × dimension × bytes per value each way per step. | 🛠 your addition to `estimation/`: a sizing function for embedding memory and all-to-all bytes, checked against a brute-force count over a toy model's tables; context [`29`](../interviews/29-recommendation-system.md), [`31`](../interviews/31-ml-training-platform.md) variant 4 |
| [ ] | Liu et al. (2022), *Monolith: Real Time Recommendation System With Collisionless Embedding Table*, arXiv (ORSUM workshop at RecSys 2022) | A collisionless embedding table: a cuckoo hash map keyed by the raw ID instead of hashing IDs into a fixed-size table, with frequency filtering and expiry of inactive IDs; online training that pushes only the touched sparse rows to serving at a minute-level interval (dense parameters daily). Verify: the collision fraction of a hashed table, $\approx 1 - e^{-n/m}$ for $n$ IDs in $m$ rows (all other IDs miss the row of a given ID with chance $(1 - 1/m)^{n-1} \approx e^{-n/m}$, so $n = m$ gives 63%), against zero for the cuckoo map, and memory saved by frequency filtering on a Zipf stream. | 🛠 your addition to `probabilistic/`: a cuckoo hash map (reuse the two-bucket kick logic of `probabilistic/cuckoo.hpp`) with admission and TTL; context [`29`](../interviews/29-recommendation-system.md) |
| [ ] | Sculley et al. (2015), *Hidden Technical Debt in Machine Learning Systems*, NeurIPS | The debt categories: entanglement ("changing anything changes everything"), hidden feedback loops, undeclared consumers, unstable data dependencies, glue code and pipeline jungles, configuration debt, monitoring in the real world. Verify one category by simulation: a hidden feedback loop narrows what a recommender ever shows. | ✅ drift monitoring: [ML repo `serving/`](https://github.com/aman1117/ml/tree/main/serving) [`monitor.hpp`](https://github.com/aman1117/ml/blob/main/serving/monitor.hpp) (`psi`, `drift`); 🛠 your addition to `observability/`: a recommender retrained each round on clicks from its own top-k, with a check that catalogue coverage collapses without exploration and holds with ε-greedy exploration (the negative control), plus a one-page audit of [`29-recommendation-system.md`](../interviews/29-recommendation-system.md) naming one debt per category and its detector |
| [ ] | Baylor et al. (2017), *TFX: A TensorFlow-Based Production-Scale Machine Learning Platform*, KDD | The platform around the trainer: data analysis and validation against a schema (anomalies, drift, training/serving skew), warm-started training, model analysis and validation that gates the push to serving. Verify the gate: inject skew between training and serving features and show the candidate model is blocked. | ✅ distribution checks: [ML repo `serving/`](https://github.com/aman1117/ml/tree/main/serving) [`monitor.hpp`](https://github.com/aman1117/ml/blob/main/serving/monitor.hpp) (`psi`, `kl`, `two_proportion_z`); 🛠 your addition to `observability/`: schema inference and validation for a feature log plus a push gate, with the skewed-feature case as the negative control; context [`29`](../interviews/29-recommendation-system.md), [`31`](../interviews/31-ml-training-platform.md) |

That is 106 papers and RFCs in 101 rows: 86 rows point to a ✅ implementation to re-derive and
compare, 37 to a 🛠 job (22 rows have both). Every 🛠 row ends with a check you write, including its
negative control.

### A suggested order

Follow the root README's [24-week plan](../README.md#how-to-study-a-24-week-plan): **one row a
week**, from the module you are studying that week (in the practice weeks, from that week's
problems). Prefer ✅ rows while you are learning a module (fast: the code exists, you are checking
your understanding against the paper); save the 🛠 jobs for the optional tracks or after the plan,
when you can take the rest of each module's group at your own pace.

| Week | Module (or problems) | Row | Why this one |
|------|----------------------|-----|--------------|
| 1 | `estimation` | Dean & Barroso, *The Tail at Scale* | Why one server's p99 is about the median of a request that waits for 100 servers: the tail math of the module, at Google scale. |
| 2 | `networking` | Eisenbud et al., *Maglev* | A load balancer as a hashing problem: the lookup table behind the module's sections 7–9. |
| 3 | `api_design` | Helland, *Life beyond Distributed Transactions* (section 3) | Entities, idempotent messages and workflows: the reason idempotency keys exist. |
| 4 | `storage_engines` | O'Neil et al., *The Log-Structured Merge-Tree* | The write path every modern KV store copies. |
| 5 | `databases` | Berenson et al., *A Critique of ANSI SQL Isolation Levels* | The anomalies, named precisely; why "repeatable read" lies. |
| 6 | `caching` | Nishtala et al., *Scaling Memcache at Facebook* | Leases, invalidation and regional pools: the module's races in production. |
| 7 | `partitioning` | Karger et al., *Consistent Hashing and Random Trees* | Where the ring comes from, and the movement bound it proves. |
| 8 | `replication` | DeCandia et al., *Dynamo* | N/R/W, vector clocks, hinted handoff and anti-entropy in one system. |
| 9 | `consensus` | Ongaro & Ousterhout, *In Search of an Understandable Consensus Algorithm* | Raft: the election restriction and why commit needs the current term. |
| 10 | `messaging` | Kreps, Narkhede & Rao, *Kafka* | The log as the unit of scale: partitions, offsets, pull consumers. |
| 11 | `stream_processing` | Akidau et al., *The Dataflow Model* | Event time, windows, triggers and accumulation as four separate questions. |
| 12 | `reliability` | Bronson et al., *Metastable Failures in Distributed Systems* | Overload that outlives its trigger: why retries and caches can keep a system down. |
| 13 | `observability` | Sigelman et al., *Dapper* | Tracing at low overhead: propagation, sampling and the span model. |
| 14 | `security` | Pang et al., *Zanzibar* | Relationship-based authorization with consistency tokens. |
| 15 | `probabilistic` | Flajolet et al., *HyperLogLog* | Counting distincts in kilobytes: the estimator and its error bound. |
| 16 | `search_geo` | Malkov & Yashunin, *HNSW* | The graph index behind most vector search: recall vs memory vs latency. |
| 17 | `blob_storage` | Huang et al., *Erasure Coding in Windows Azure Storage* | Local reconstruction codes: durability and repair cost per byte stored. |
| 18 | `architecture` | Garcia-Molina & Salem, *Sagas* | Business transactions without 2PC: compensation as a design tool. |
| 19 | `principal` | Elhemali et al., *Amazon DynamoDB* (2022) | A decade of a production system's trade-offs, told as decisions and their revisit triggers. |
| 20 | 12, 22, 29, 09 | Brin & Page, *The Anatomy of a Large-Scale Hypertextual Web Search Engine* | The crawler and the search engine of this week's problems, as first built. |
| 21 | 27, 28, 36, 23 | Beaver et al., *Finding a Needle in Haystack* | The photo store behind problem 27: metadata in RAM, one disk read per photo. |
| 22 | 31, 33, 34, 35 | Armbrust et al., *Delta Lake* | Problem 34's core: ACID commits on an object store with put-if-absent. |
| 23 | 37, 38, 39, 40 | Sculley et al., *Hidden Technical Debt in Machine Learning Systems* | What breaks in the ML-backed systems of this week (ads, fraud, moderation) after launch. |
| 24 | 41, 42, 43, 32 | Verma et al., *Borg* | Problem 43 as Google built it: cells, priorities, quotas and preemption. |


---

## 2. Books and long-form

Read papers for mechanisms; read these for the map that connects them.

| Book / series | What to read when |
|---------------|-------------------|
| Martin Kleppmann, *Designing Data-Intensive Applications*, O'Reilly, 2017 | Alongside Part 2: chapter 3 (storage), 5 (replication), 6 (partitioning), 7 (transactions), 8–9 (the trouble with distributed systems, consistency and consensus); chapters 10–11 before `stream_processing/`. The best single book for this repo. |
| Betsy Beyer et al. (eds.), *Site Reliability Engineering*, O'Reilly, 2016 (free at [sre.google/books](https://sre.google/books/)) | With `reliability/` and `observability/`: "Handling Overload", "Addressing Cascading Failures", "Monitoring Distributed Systems", "Postmortem Culture". |
| Betsy Beyer et al. (eds.), *The Site Reliability Workbook*, O'Reilly, 2018 (same site) | With the SLO sections of `observability/`: "Implementing SLOs" and "Alerting on SLOs" are the source of the multi-window burn-rate alerts in `observability/slo.hpp`. |
| Alex Petrov, *Database Internals*, O'Reilly, 2019 | Part I with `storage_engines/` (B-tree variants, LSM-trees, recovery); Part II with `replication/` and `consensus/` when you want the algorithms in more depth. |
| Roberto Vitillo, *Understanding Distributed Systems*, 2021 | A short, practical tour of communication, coordination, scalability and resiliency: read it first if DDIA feels long, or as a review in the week before interviews. |
| Amazon Builders' Library ([aws.amazon.com/builders-library](https://aws.amazon.com/builders-library/)) | One article as you reach each module: timeouts, retries and backoff with jitter; load shedding; shuffle sharding; static stability; caching challenges; insurmountable queue backlogs. Short, production-tested, full of the "why". |

## 3. Further reading (blogs, theses, analyses)

Not papers, but each one changed how practitioners build systems. Same rule: implement or
verify, then log it.

| Done | Reading | What to implement / verify | Where |
|------|---------|----------------------------|-------|
| [ ] | Martin Kleppmann (2016), *How to do distributed locking* (blog) | A GC pause outlives the lease and the paused client writes anyway: reproduce it, fix it with fencing tokens, and explain why timing assumptions make Redlock unsafe for correctness. | ✅ `consensus/lock.hpp` (`gc_pause_story`) |
| [ ] | Diego Ongaro (2014), *Consensus: Bridging Theory and Practice*, Stanford PhD thesis | ReadIndex and lease-based reads; single-server membership changes. | ✅ `consensus/raft.hpp` (read modes `readindex`, `lease`); 🛠 `consensus/` exercise 5 |
| [ ] | Jay Kreps (2013), *The Log: What every software engineer should know about real-time data's unifying abstraction* (LinkedIn Engineering) | The log as the source of truth and tables as its materialized views; build a read model from an event log and replay it. | ✅ `architecture/event_sourcing.hpp` (`BalanceProjection`, `replay_cost`) |
| [ ] | Marc Brooker (2015), *Exponential Backoff And Jitter* (AWS Architecture Blog) | Full jitter vs equal jitter vs none on a contended resource: total calls and completion time. | ✅ `reliability/resilience.hpp` (`backoff`, `simulate_contention`) |
| [ ] | Pat Helland (2007), *Life beyond Distributed Transactions: an Apostate's Opinion*, CIDR | Entities as the unit of atomicity, idempotent messages between them, workflows instead of distributed transactions. | ✅ `architecture/saga.hpp`, `api_design/idempotency.hpp` |
| [ ] | Jepsen analyses ([jepsen.io/analyses](https://jepsen.io/analyses)) | Read one analysis a month; reproduce its anomaly class with this repo's checkers. | ✅ `consensus/linearizability.hpp`, `databases/scheduler.hpp` (`find_serial_order`) |

The case studies in every module and in [`../case_studies/`](../case_studies/) cite the
engineering blogs and postmortems behind each concept; this page sticks to papers.

---

## 4. Implementation log

One line per session. Keep it honest: what you implemented, how you checked it, what confused
you. A row without a check is a reading note, not a done paper.

| Date | Paper / section | Code (file:function) | Check (how verified) | Notes / open questions |
|------|-----------------|----------------------|----------------------|------------------------|
| YYYY-MM-DD | | | | |
