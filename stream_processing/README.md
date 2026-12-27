# Stream processing: from MapReduce to watermarks and exactly-once

This folder builds both halves of large-scale data processing from scratch. **Batch**: an
in-process MapReduce with a hash partitioner, sort-based shuffle, combiners, joins, skew salting,
worker deaths, re-execution and backup tasks. **Streams**: event time, tumbling/sliding/session
windows, watermarks, allowed lateness, side outputs, retractions, interval and temporal joins,
backpressure, and Flink-style aligned checkpoint barriers over a replayable log that survive
random crashes with exactly-once output. **Tables**: a Delta-style lakehouse table on a simulated
object store, with a put-if-absent transaction log, optimistic concurrency, time travel,
compaction, vacuum and data skipping. No Hadoop, Spark, Flink, Kafka client or Delta library: you
see every line of the C++, and a check compares every engine with a brute-force batch answer.

> **Prerequisite:** [`../messaging/`](../messaging/) (the partitioned log, offsets, idempotent
> producers and transactions every stream job reads and writes), [`../partitioning/`](../partitioning/)
> (hash partitioning and hot keys: a shuffle *is* a repartition), [`../storage_engines/`](../storage_engines/)
> (the LSM tree under RocksDB state). Helpful: [`../estimation/`](../estimation/) (Little's law).
>
> **Used by:** [`../interviews/18-ad-click-aggregator.md`](../interviews/18-ad-click-aggregator.md),
> [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md),
> [`../interviews/12-ride-hailing.md`](../interviews/12-ride-hailing.md) (surge pricing),
> [`../interviews/08-typeahead.md`](../interviews/08-typeahead.md) (trending),
> [`../interviews/22-search-engine.md`](../interviews/22-search-engine.md) (index builds),
> [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md).
> Approximate streaming (sketches) lives in [`../probabilistic/`](../probabilistic/).

<!-- maths -->
> **Maths for this module:** [Fenceposts and windows](https://github.com/aman1117/math/blob/main/counting/README.md#fenceposts-and-windows) (windows) · [Monotone sequences and limits](https://github.com/aman1117/math/blob/main/sequences_sums/README.md#monotone-sequences-and-limits) (watermarks) · [Percentiles](https://github.com/aman1117/math/blob/main/statistics/README.md#percentiles) (how late is late) · [Commutative, associative, idempotent](https://github.com/aman1117/math/blob/main/sets_orders/README.md#commutative-associative-idempotent) (partial aggregates) · [Backlogs: queues as water tanks](https://github.com/aman1117/math/blob/main/queueing/README.md#backlogs-queues-as-water-tanks) (backpressure and catch-up) · [Zipf, Pareto and the 80/20 rule](https://github.com/aman1117/math/blob/main/distributions/README.md#zipf-pareto-and-the-8020-rule) (skewed keys). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#stream_processing).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `mapreduce.hpp`, `mapreduce.cpp` | `run_job()`: M map and R reduce tasks, `hash_partitioner` over a `stable_hash` (CRC-32) that is the same on every machine, map-side sort, optional **combiner**, k-way merge on the reduce side (`merge_runs`, a heap of run heads), **worker deaths** (completed map output lost with the disk), flaky attempts, atomic vs non-atomic commit. Jobs: word count, inverted index, **reduce-side join**, **broadcast join**, **salted join**. `simulate_makespan()`: a cluster with stragglers and **backup tasks**. |
| `stream.hpp`, `stream.cpp` | `make_stream()` (Poisson events with a delay tail), `TumblingWindows`, `SlidingWindows`, `SessionWindows`, and `WindowOperator`: keyed event-time windows, **bounded-out-of-orderness watermark**, early / on-time / late firings, **allowed lateness**, **side output**, session merges with **retractions**, state cleanup. References `batch_windows`, `predict_late`, `processing_time_windows`. Joins: `interval_join`, `temporal_join`. `simulate_backpressure()`. |
| `checkpoint.hpp`, `checkpoint.cpp` | Exactly-once (`Pipeline`): a replayable partitioned log, sources -> keyed counting operators -> sink, a seeded scheduler, bounded channels, **aligned checkpoint barriers**, crash at any step, restore + rewind + replay; **transactional**, **idempotent** and **direct** sinks. |
| `lakehouse.hpp`, `lakehouse.cpp` | A **lakehouse table** from scratch: `ObjectStore` (PUT/GET/LIST + `put_if_absent`, `put_if_match`), `DeltaTable` (numbered JSON log of `add`/`remove`/`txn` actions, checkpoints every 10 commits, `snapshot(version)` time travel), `Transaction` (optimistic commit, Delta's conflict rules, Serializable vs WriteSerializable), `run_concurrent()` (writers and readers interleaved as C++20 coroutines), `optimize`, `vacuum` (age-based retention; `vacuum_during_write`), `stream_sink` (idempotent epochs), `scan` with min/max **data skipping**, `zorder_key`, and `PointerTable` (Iceberg-style catalog pointer: CAS vs last-writer-wins). |
| `streaming_check.cpp` | 40 checks: every engine vs a brute-force or batch reference over seeded random inputs, plus negative controls that must fail (inconsistent partitioner, non-atomic commit, processing-time windows, processing-time lookup join, unaligned snapshots, append sink, commits without conflict checks, a last-writer-wins table pointer, a vacuum retention shorter than a running write). ~1 s. |
| `watermark_visual.cpp` | 16 click events arriving out of order into the real `WindowOperator` (watermark, windows open/fired/purged, late firings, a side-output drop), then the barrier protocol of `checkpoint.hpp` with a crash and replay. |
| `make_figures.cpp` -> `images/` | The ten figures below, from real runs of the code (~2 s). |

### Suggested order

1. Read sections 1-3, run `./run stream_processing/mapreduce` (<1 s) and read `run_job()` in
   `mapreduce.hpp`: the whole engine is about 50 lines.
2. Read sections 4-5 (Spark, joins and skew), then section 6 with
   `./run stream_processing/lakehouse` (<1 s) open: read `Transaction::commit` and
   `conflict_with`, then watch two writers race for the same log record.
3. Read sections 7-8, then run `./run stream_processing/watermark_visual` and press Enter
   through part 1: 16 events with the watermark drawn under them.
4. Read sections 9-10 and run `./run stream_processing/stream` (<1 s).
5. Read sections 11-12, finish part 2 of the visual (barriers, a crash, the replay) and run
   `./run stream_processing/checkpoint` (<1 s).
6. Run `./run stream_processing/streaming_check` (~1 s): every claim so far, checked.
7. Read sections 13-16, the case studies and the principal lens; then answer the interview
   questions out loud and do the four "break it" exercises.

Redraw the pictures with `./run stream_processing/make_figures`. Run everything from the
repo root. `./run` builds the program first if needed.

---

## 1. Batch and stream: bounded and unbounded data

**The problem.** You have a log of events (clicks, payments, GPS pings) and need answers from it.
**Bounded** data (yesterday's 4 TB of logs) can be read entirely, sorted and shuffled: the result
is *complete* but hours *late*. **Unbounded** data never ends: you must answer seconds after
events happen without ever seeing "all" of it, while events arrive late and out of order. Every
streaming result is a bet on completeness traded against latency.

Batch descends from the **Unix pipeline** (`cat log | awk | sort | uniq -c` is a one-machine
MapReduce over immutable input). Streaming is the same dataflow with the end of the input
removed; the new hard parts are time (section 7), completeness (9), state (11) and failure
without "just rerun the job" (12).

```mermaid
flowchart LR
    APPS["Apps, devices, services"] --> LOG["Durable log<br/>Kafka / Kinesis"]
    DB[("OLTP databases")] -->|"CDC"| LOG
    LOG --> STREAM["Stream processor<br/>seconds"]
    LOG --> LAKE[("Data lake<br/>object storage")]
    LAKE --> BATCH["Batch engine<br/>hours"]
    STREAM --> SERVE[("Serving stores<br/>KV, OLAP, search")]
    BATCH --> SERVE
    SERVE --> USERS["Dashboards, APIs, models"]
```

The durable, replayable log (see [`../messaging/`](../messaging/)) is the hinge: the *same*
events feed a stream job now and a batch job tomorrow, and a fixed job can re-run from an old
offset. That property makes exactly-once (section 12) and Kappa (section 15) possible.

| | Batch | Stream |
|---|---|---|
| Input / latency | bounded files; minutes to hours | unbounded log; ms to seconds |
| Completeness | by construction | a heuristic (watermark) plus corrections |
| Recovery | rerun a task from immutable input | restore a state snapshot, replay the log from offsets |
| State | rebuilt each run (sort + group) | long-lived, per key, checkpointed |
| Engines | MapReduce, Spark, Trino, BigQuery | Flink, Kafka Streams, Spark Structured Streaming, Dataflow |

**When not to stream:** if someone acts on the answer once a day, batch is cheaper, simpler and
complete. A stream job is a 24/7 stateful distributed system with on-call.

## 2. MapReduce: map, shuffle, reduce

**The problem.** Count words in 1 PB of pages. One machine at 1 GB/s needs $10^{6}$ s (12 days);
a thousand machines could take 17 minutes if someone handled partitioning, data movement,
failures and slow machines. Dean & Ghemawat (OSDI 2004): users write two pure functions, the
framework does the rest.

```mermaid
flowchart LR
    S0["split 0"] --> M0["map, partition,<br/>sort, combine"]
    S1["split 1"] --> M1["map, partition,<br/>sort, combine"]
    M0 -->|"hash k mod 2 = 0"| R0["reducer 0: merge runs,<br/>reduce per key"]
    M0 -->|"= 1"| R1["reducer 1"]
    M1 --> R0
    M1 --> R1
    R0 --> O0[("part-00000, atomic rename")]
    R1 --> O1[("part-00001")]
```

Split the input (16-64 MB pieces in the paper); **map** to `(k2, v2)`; **partition** with
`hash(k2) mod R`; sort each partition on the mapper's local disk; **shuffle** (each reducer
fetches its run from all M mappers); **merge** the sorted runs; **reduce** once per key; commit
the output by atomic rename. The core of `mapreduce.hpp` (`Mid` is a pair `(k2, v2)`):

```cpp
// abridged: the statistics are left out
template <class In, class Mid, class Out>
std::vector<std::vector<Mid>> run_map_task(const Job<In, Mid, Out>& job, std::span<const In> split, int n_reducers) {
    std::vector<std::vector<Mid>> buckets(static_cast<std::size_t>(n_reducers));
    for (const In& record : split)
        for (const Mid& kv : job.mapper(record)) buckets[job.partitioner(kv.first, n_reducers)].push_back(kv);
    for (std::vector<Mid>& bucket : buckets) {  // sort by key (the "spill" sort), then combine
        std::stable_sort(bucket.begin(), bucket.end(), [](const Mid& a, const Mid& b) { return a.first < b.first; });
        if (job.combiner) bucket = reduce_groups(bucket, job.combiner);
    }
    return buckets;
}

template <class In, class Mid, class Out>
std::vector<Out> run_reduce_task(const Job<In, Mid, Out>& job, const std::vector<std::vector<Mid>>& runs) {
    return reduce_groups(merge_runs(runs), job.reducer);  // k-way merge, then one reduce call per key
}
```

**The partitioner must be a pure function of the key, identical on every machine.** `std::hash`
promises less: equal results only within one run of one program (a library may add a random salt),
so two workers could route "the" differently; the module uses CRC-32 (`stable_hash`). The negative
control routes keys inconsistently: **140 of 140 words** come out of several reducers with partial
counts.

**The combiner** is a map-side mini-reduce, legal only for associative and commutative
aggregates (sum, count, max; mean as `(sum, count)`; not median): the values may be grouped in any
way and taken in any order. For sums that holds: (1 + 2) + 9 = 1 + (2 + 9). For medians it does
not: the medians of {1, 2, 9} and {10} are 2 and 10, the median of all four numbers is 5.5, and no
rule gets 5.5 from 2 and 10 alone. With a combiner each mapper ships at most
one record per key per reducer. On the check's Zipf corpus: **18,000 shuffled records -> 1,327
(93% less)**. The shuffle crosses the network and is usually the most expensive phase.

**Why sort?** A reducer can then merge runs from disk and hold one key's values at a time, so
keys need not fit in memory, and *secondary sort* comes free: sort by `(user, time)`, partition by
`user`, and each reducer sees a user's events in time order (batch sessionization).

**Trade-offs and when not to use it.** Every intermediate result is materialised (map output
locally, job output replicated), which buys fault tolerance and makes 10-stage pipelines and
iterative algorithms slow (section 4). For interactive queries use an MPP SQL engine; for 10 GB,
use one machine.

## 3. Fault tolerance by re-execution, stragglers and backup tasks

**The problem.** If a machine fails once every 3 years, 2,000 machines see
$2000 / (3 \times 365) \approx 1.8$ failures a day. Separately, some machines are always *slow*
(a failing disk, a noisy neighbour), and a job is as fast as its slowest task.

**Re-execution.** Tasks are deterministic functions of immutable input, so the master simply
reruns a failed one. `run_job()` simulates the paper's cases: an attempt dies mid-way
(`flaky_maps`, `flaky_reduces`); a worker dies *after* its maps completed (`dead_workers`), so
their outputs on its local disk are lost and **completed** maps are re-executed (completed reduces
are safe in the replicated file system); and the reducer commit is an atomic rename. Over 20
random jobs: **64 extra map attempts, 24 completed maps lost, output identical every time**. With
`atomic_commit = false`, one failed attempt publishes **19 duplicate rows**. The fine print: a
mapper that reads the clock or draws random numbers gives different output when re-executed, which is
why every exactly-once system (section 12) insists on determinism.

**Backup tasks.** Near the end of the job, schedule a duplicate of each in-progress task on an
idle worker and take the first to finish. `simulate_makespan()` with machines 5x slower:

| 1,000 tasks on 100 workers | job time (task-times) | vs ideal 10 |
|---|---|---|
| no stragglers | 10.48 | +5% (wave quantization, task jitter) |
| 1% slow machines | 12.05 | +21% |
| 5% slow machines | 14.93 | +49% |
| 5% slow + **backup tasks** | **11.02** | +10% |
| 20% slow + backup tasks | 11.75 | +18% |

![MapReduce speed-up vs workers and stragglers](images/mapreduce_stragglers.svg)

**What to look at:** left (log-log), without stragglers speed-up tracks the ideal line until
waves run out: 1,000 tasks on 400 workers is 2.5 waves, and half a wave still takes a whole
task-time, so 3 waves are needed and the speed-up is at best 1,000 / 3 = 333 (324 here, not 400).
With 5% slow machines it bends early: 67x on 100 workers, 182x on 400; backups restore 91x and
320x. Right, job time jumps as soon as *1%* of machines is slow: with 100 machines at least one is
slow 1 - 0.99¹⁰⁰ = 63% of the time, and one task that lands on it in the last wave finishes 5x
late and delays the whole job; backups flatten the curve. The paper saw the same at scale: its 1 TB sort
took 44% longer with backup tasks disabled.

Backups cost a few percent of duplicated work and are safe only because tasks are idempotent.
The LATE scheduler (Zaharia et al., OSDI 2008) speculates on the longest *estimated time left*.
**When not to use them:** tasks with external side effects, a saturated cluster, or slowness
caused by *data skew* (the backup has the same oversized input: section 5).

## 4. Dataflow engines: Spark and the DAG

**The problem.** A real pipeline is 5-20 MapReduce jobs chained through the distributed file
system, each writing a 3x-replicated intermediate result; iterative algorithms re-read the same
input every iteration. Most of the time is I/O nobody needed.

**The idea.** Describe the whole computation as a DAG and let the engine plan it: pipeline
operators in memory, materialise only at shuffle boundaries, cache reused datasets. Spark's
**RDDs** (Zaharia et al., NSDI 2012) recover a lost partition from its **lineage** (the
deterministic transformations that produced it) instead of replicating intermediate data.

| | Narrow dependency | Wide dependency (shuffle) |
|---|---|---|
| Definition | child partition depends on a bounded set of parent partitions | child partition depends on *all* parent partitions |
| Examples | `map`, `filter`, `union`, join of co-partitioned inputs | `groupByKey`, `reduceByKey`, `join`, `repartition`, `sort` |
| Execution | pipelined in one task, in memory | stage boundary: map-side write, network fetch |
| Lost partition | recompute one parent | may recompute every parent (so shuffle files are kept) |

The scheduler cuts the DAG into **stages** at wide dependencies; the shuffle between stages is
exactly section 2's map-side write and reduce-side fetch. A 20-step pipeline becomes one job
with a few shuffles instead of 20 replicated writes. Trade-offs: long lineages (100 iterations)
are expensive to recompute, so you checkpoint every N iterations (the interval trade-off again,
section 12); caches that stop fitting in memory spill and fall off a cliff; declarative
DataFrames/SQL beat hand-written RDD code because the optimizer prunes columns and picks joins.
**When not to use a cluster:** below roughly 100 GB, one machine with DuckDB or Polars is often
faster and always simpler.

## 5. Batch joins and skew

Enrich 50,000 clicks with each user's country: three strategies, the first two in `mapreduce.hpp`
and checked against a nested-loop join.

| Strategy | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Sort-merge (reduce-side)** `reduce_side_join` | map both tables to `(key, tagged row)`, shuffle by key, join in the reducer | any sizes | shuffles both sides; hot keys overload one reducer | both sides large |
| **Broadcast hash** `broadcast_join` | ship the small table to every task as a hash map | no shuffle of the big side; immune to skew | small side must fit in memory | one side small (Spark's default threshold is 10 MB) |
| **Co-partitioned** | both inputs already partitioned identically | free | needs identical upstream partitioning | bucketed tables, topics with the same key and partition count |

**Skew.** Real keys follow power laws (a bot, a celebrity, a `null` user id), and hash
partitioning sends all of a key's rows to one reducer, a straggler that backup tasks cannot fix.

![Skewed join partition sizes](images/join_skew.svg)

**What to look at:** 50,000 Zipf(1.1) clicks joined over 16 reducers. Zipf(1.1) means that the
i-th most active user clicks in proportion to $1 / i^{1.1}$, so user 1 has about twice as many clicks
as user 2 ($2^{1.1} = 2.1$). With plain
`hash(user_id) mod 16` (red) the biggest reducer gets **11,288** records against a mean of
**3,188** (max/mean **3.54**): the job runs ~3.5x longer than a balanced one. Salting the 8
hottest keys 16 ways (blue) cuts the maximum to 6,135 (**1.92**); not 1.0, because the 9th, 10th
... hottest keys stay unsalted and hashing 1,000 keys into 16 buckets has its own variance (see
[`../partitioning/`](../partitioning/)).

**Salting** (`salted_join_input`): give each big-side row of a hot key a salt `0..S-1` and
replicate that key's small-side row S times, so the join key `(user_id, salt)` spreads the work
over up to S reducers. You must find hot keys first (sampling, a heavy-hitters sketch from
[`../probabilistic/`](../probabilistic/)), or let Spark 3's **Adaptive Query Execution** split
oversized shuffle partitions at runtime. Other fixes: two-phase aggregation (what a combiner does
for free), broadcasting the hot keys, and filtering junk keys before the shuffle, which fixes a
surprising share of real skew incidents. **When not to salt:** non-decomposable aggregates or a
large replicated side.

## 6. Lakehouse tables: ACID on an object store

**The problem.** Batch jobs and stream sinks write files to object storage (S3, GCS, ADLS), and
a "table" there used to be a directory: whatever a listing returns. A reader listing mid-job sees
half the new files, a failed job leaves partial output, two jobs overwriting one partition
interleave their deletes and writes, and listing millions of files is slow. The reducer's atomic
rename (section 2) does not exist on S3, and renaming 400 files is not atomic anywhere.

| Option | How it works | Pros | Cons |
|---|---|---|---|
| **Warehouse** (Redshift, BigQuery, Snowflake) | columnar tables, schema on write, engine owns storage | fast SQL, ACID, governance | proprietary; ML and non-SQL must export |
| **Data lake** (S3/GCS/ADLS + Parquet/ORC) | files in object storage (roughly \$20-25 per TB-month at list price), schema on read | cheap, open, any engine | no transactions; concurrent writers corrupt tables |
| **Lakehouse** (Delta Lake, Apache Iceberg, Apache Hudi) | open files + a transaction log of table snapshots | ACID, time travel, batch and streaming write the same table | compaction, vacuum and commit contention to operate |

Columnar Parquet (inspired by Dremel, VLDB 2010) stores each column contiguously with dictionary
and run-length encoding, so reading 3 of 100 columns reads about 3% of the bytes. A **table
format** adds the missing piece: an ordered log of which files make up each version of the
table. `lakehouse.hpp` builds one the way the Delta Lake paper (Armbrust et al., VLDB 2020)
describes, on a simulated object store whose only atomic primitive is a conditional PUT.

### 6.1 The log is the table

Data files are immutable and get fresh unique names, so writing one changes nothing visible.
The table *is* `_delta_log/`: zero-padded, numbered JSON records, each a list of actions (`add`
a file with its partition values and per-column min/max statistics, `remove` a file, `txn`,
`commitInfo`). Version $v$ is the replay of records 0 to $v$. `./run stream_processing/lakehouse`
prints record 1 of its demo table:

```text
{"add": {"dataChange": true, "partitionValues": {"day": "d0"}, "path": "sales/day=d0/part-00001.parquet",
         "stats": {"maxValues": {"id": 2, "x": 900, "y": 7}, "minValues": {"id": 1, "x": 5, "y": 3}, "numRecords": 2}}}
{"commitInfo": {"day": "d0", "isBlindAppend": true, "isolationLevel": "write_serializable", "opId": 0,
                "operation": "WRITE", "readVersion": 0, "timestamp": 0.0}}
```

Replaying thousands of JSON records per query would be slow, so every 10th commit (Delta's
default) also writes a **checkpoint** that summarises the live files, and readers start from the
newest checkpoint and replay only the tail; a small `_last_checkpoint` object tells them where to
start listing. The check reconstructs **330 versions** both ways (checkpoint + tail, and full
replay from version 0): identical. Because a snapshot is a fixed list of immutable files, **time
travel** (`snapshot(version=17)`) is free until the old files are deleted.

### 6.2 Commit: put-if-absent and optimistic concurrency

A writer (1) reads the latest version $r$, (2) writes its data files, (3) tries to create record
$r + 1$ with an atomic **put-if-absent**. Exactly one writer can create a given record name, so
the log is a total order of commits without a lock server:

```mermaid
sequenceDiagram
    participant A as Writer A
    participant S as Object store
    participant B as Writer B
    A->>S: list log, latest version 7
    B->>S: list log, latest version 7
    A->>S: PUT data files part-a1, part-a2
    B->>S: PUT data file part-b1
    A->>S: put-if-absent 0008.json
    S-->>A: created, A is version 8
    B->>S: put-if-absent 0008.json
    S-->>B: already exists
    B->>S: GET 0008.json and check conflicts
    Note over B: no conflict: retry as 9<br/>with the same data files
    B->>S: put-if-absent 0009.json
    S-->>B: created, B is version 9
```

```cpp
// lakehouse.hpp, Transaction::commit (abridged; a coroutine, so the scheduler interleaves writers)
const std::string record = encode(staged);
for (i64 v = staged.info.read_version + 1;; ++v) {  // ++v is the rebase: no data file is rewritten
    const bool won = table.store.put_if_absent(table.log_key(v), record);
    co_await yield();
    if (won) {
        status = "committed";
        version = v;
        co_return;
    }
    const Commit winner = table.read_commit(v);  // someone else is version v
    co_await yield();
    const std::optional<std::string> conflict = check_conflicts ? conflict_with(winner) : std::nullopt;
    if (conflict) {
        status = *conflict;  // the operation runs again on a fresh snapshot
        co_return;
    }
}
```

A loser that does not conflict just retries one version later; a loser that does conflict must
**re-execute** (re-read, recompute, rewrite). `conflict_with` implements Delta's rules:

| Conflict | The winning commit... | Typical cause |
|---|---|---|
| ConcurrentAppend | added data files in a partition this transaction read | an UPDATE/MERGE raced an insert into its partition |
| ConcurrentDeleteRead | removed a file this transaction read | two UPDATEs, or a compaction vs an UPDATE |
| ConcurrentDeleteDelete | removed a file this transaction also removes | two compactions of the same files |
| ConcurrentTransaction | committed for the same streaming `appId` | two copies of one streaming job |
| MetadataChanged | changed the table's metadata (schema, properties) | `ALTER TABLE ... ADD COLUMNS` or a schema-evolving write racing any writer, even a blind append (its files match the old schema) |
| ProtocolChanged | changed the protocol (reader/writer features), or raced a create/replace | a table upgrade (e.g. enabling deletion vectors) during writes; two jobs creating one table |

In the check an `ALTER` (`Transaction::set_schema`) wins against a blind append that read the
same version, and the append fails with **MetadataChanged** instead of rebasing: schedule schema
changes between batches.

**Isolation levels.** A *blind append* (an INSERT that read nothing) conflicts with nothing but a
metadata or protocol change in
Delta's default **WriteSerializable** mode: if it lands while an UPDATE of its partition is in
flight, the UPDATE commits without seeing it, and the result is serializable with the append
moved *after* the UPDATE, even though the log shows it before. **Serializable** treats that as a
ConcurrentAppend and re-runs the UPDATE. Compaction rewrites files with `dataChange=false`, so it
never conflicts with appends, only with writers that touch the same files.

**What the check shows** (6 writers x 6 random operations on 2 partitions: blind appends,
`UPDATE ... SET v = v + 1 WHERE day = d`, partition overwrites, compactions; 10 seeded runs):

- 8 concurrent blind appenders, 8 runs: in every run all 40 commits land in versions 1-40, after
  **1,338 lost put-if-absent races** in total, each settled by a rebase without rewriting data.
- Serializable: the final table equals a **serial replay in log order** after 156
  ConcurrentAppend and 15 ConcurrentDeleteRead re-executions; each of the 330 versions equals the
  replay of its log prefix (time travel); 120 readers reading their snapshot file by file while
  others committed and compacted saw exactly their version.
- WriteSerializable: equal to a serial replay in which **31 blind appends** move after the
  concurrent UPDATE or overwrite that did not see them (6 of 10 final tables differ from a
  log-order replay). That is the documented anomaly, not a bug: choose Serializable when the
  history's order must be the serial order.
- **Negative control:** rebasing *without* conflict checks leaves 10 of 10 runs wrong with **168
  duplicated rows**: two UPDATEs that read the same file both remove it and both add a rewritten
  copy, a lost update made visible.

**Pointer-swap formats.** Iceberg commits differently: each commit writes a new immutable
metadata file (snapshots, manifests, ultimately the file list), then atomically swaps the
catalog's "current metadata" pointer from the version it read to the new one; on failure it
re-reads, re-applies its changes if its assumptions still hold, and retries
(`commit.retry.num-retries`, 4 by default). `PointerTable` implements both the compare-and-swap
and the tempting shortcut, a plain PUT of a mutable `latest` pointer:

| 6 writers x 5 appends, 5 seeds | Appends that survive | Retries |
|---|---|---|
| compare-and-swap on the pointer (Iceberg catalogs, S3 `If-Match`) | **150 / 150** | 295 |
| plain PUT of `latest` (last writer wins) | **40 / 150** | none: losers never know |

The last-writer-wins table *loses 73% of acknowledged commits* silently: every writer saw
success. On S3 this used to be the hard part: when the Delta paper was written S3 had neither
put-if-absent nor atomic rename, so Databricks ran a small coordination service for log writes
only. S3 added conditional writes in 2024 (`If-None-Match` in August, `If-Match` in November);
GCS and ADLS had them earlier, and Iceberg's catalogs (Hive Metastore, JDBC, REST, AWS Glue)
provide the compare-and-swap.

![Lakehouse: contention, data skipping, small files](images/lakehouse.svg)

**What to look at:** left, the price of optimism on one table. Blind appends never re-execute,
but every lost race is one more conditional PUT and log read: **9.4 log writes per commit with 16
writers**. Same-partition UPDATEs conflict instead: **4.3 full re-executions per commit** at 16
writers (each re-reads and rewrites the partition), 0.43 at 2. A table commits at most about one
log record per conditional-PUT round trip (the paper notes the commit rate is bound by that
latency), so high-rate writers must batch: one commit per micro-batch or checkpoint, never per
record. Contention is fixed by design, not retries: partition so that concurrent jobs touch
disjoint partitions, make the predicates explicit (`WHERE day = ...`), and funnel updates to one
hot partition through one writer. Middle and right: next two subsections.

### 6.3 Exactly-once streaming writes, compaction and vacuum

**Streaming sinks.** A stream job commits each checkpoint's output (section 12) as one table
commit carrying a `txn` action `(appId, version = epoch)`. After a crash the job re-runs the
epoch; the sink reads the table's last `version` for its `appId` and skips epochs already
committed. `stream_sink` with a 40% replay chance per epoch: **60 of 60 rows** with the `txn`
action, **15 duplicate rows** without. One table commit per epoch is also why the commit rate
above is rarely the bottleneck.

**Compaction** (Delta `OPTIMIZE`, Iceberg `rewrite_data_files`) reads many small files of a
partition and commits "remove these, add this one" with `dataChange=false`: readers and appenders
are unaffected, and the rows are identical (checked). **Vacuum** (Delta `VACUUM`, Iceberg
`expire_snapshots` plus `remove_orphan_files`) deletes data files the latest version does not
reference, but only once they are **older than a retention threshold** (7 days by default in
Delta): a removed file counts from the commit that removed it, an untracked file from when it
was written.

```cpp
// lakehouse.hpp, vacuum: for every data file that the latest version does not reference
double unused_since = store.created(path);  // an orphan, or the staged file of a running writer
if (const auto removed = snap.removed_at.find(path); removed != snap.removed_at.end())
    unused_since = table.read_commit(removed->second).info.timestamp;  // when it stopped being current
if (unused_since > cutoff) continue;
store.erase(path);
```

The threshold protects two different things, and the check covers both:

1. **Readers of old versions.** After 200 hourly UPDATEs, `vacuum()` at hour 200 (cutoff hour
   32) deletes 31 files: versions 32-200 read exactly as before; the 31 older ones fail with
   `FileNotFound`, loudly. Deleting is what ends time travel, and a long query or lagging
   streaming reader on a vacuumed version fails the same way.
2. **Writers that have not committed yet.** Staged files are unreferenced until the commit
   lands, so to vacuum they look like orphans. In `vacuum_during_write` a vacuum runs 2 hours
   into a 3-hour write: with 168 h retention the staged file survives; with 1 h (the negative
   control) it is deleted, the commit **still succeeds**, and every read of the latest version
   throws `FileNotFound`: a corrupted table, not a failed job.

Hence Delta's rule: retention must exceed the longest-running transaction *and* the longest
reader lag, and `VACUUM` refuses less than 7 days unless you disable the safety check
(`spark.databricks.delta.retentionDurationCheck.enabled`); `vacuum(table, 24)` throws
here too. Iceberg's `remove_orphan_files` likewise only deletes files older than 3 days by default.

### 6.4 Reading less: data skipping, Z-order and joins

The `stats` in every `add` action let a planner skip files without opening them: a query
`WHERE x BETWEEN 100 AND 131` reads only files whose $[\min x, \max x]$ overlaps. Skipping never
changes the answer (60 random predicates over 3 layouts equal a full scan in the check), but how
much it skips depends entirely on **how rows are clustered into files**. Middle panel, 20,000
rows in 200 files, predicates covering 3% of a column's range:

| Layout | Files read: predicate on x | Predicate on y | Why |
|---|---|---|---|
| arrival order (no clustering) | 100% | 100% | every file spans the whole domain of both columns |
| sorted by x | **4%** | 100% | each file holds a narrow x-range; y is random within it |
| Z-order on (x, y) | 17% | 12% | each file holds a compact 2-D patch: both columns skip |

Sorted by x, each file covers 1024 / 200 = 5.1 values of x. A 32-wide range spans 32 / 5.1 = 6.3
files' worth, and because it usually starts in the middle of a file it touches one more on average:
$32 / (1024/200) + 1 \approx 7$ files (3.6%). The
**Z-order** (Morton) key interleaves the bits of x and y (`zorder_key`). For x = 5 = 101 and
y = 3 = 011, taking one bit of y, then one of x, gives 01 10 11 = 27. Nearby points get nearby keys, so
they share files and either predicate prunes most of them, at the cost of x-only queries (4% to 17%).
y skips a little more than x (12% against 17% read) because it supplies the first bit: 200 files use
up only the first 7 or 8 bits of the key, which cut y one step finer than x. Delta
(`OPTIMIZE ... ZORDER BY`), Iceberg (sort or Z-order rewrite strategies) and Databricks' liquid
clustering all apply this idea. Partitioning is the coarse version: `day=` directories prune
whole partitions, but partitioning by a high-cardinality column creates the small-file problem.
Iceberg's **hidden partitioning** stores a transform (`day(ts)`, `bucket(16, id)`) in metadata so
queries on `ts` prune without users naming a partition column.

**Joins over table stats.** The planner reads row counts and sizes from the log without
touching data, so it knows whether a table (after skipping) fits under the broadcast threshold
(Spark's default is 10 MB): broadcast it and the big side is never shuffled; otherwise it is a
shuffle (sort-merge) join with section 5's skew problems. Identically bucketed tables join
partition by partition without a shuffle.

### 6.5 The small-file problem

Right panel: a streaming sink with 8 writer tasks commits 8 tiny files per checkpoint. After 60
commits a full scan opens **480 files**; with `OPTIMIZE` every 10 commits it opens **3** (and
never more than 82, just before an `OPTIMIZE`: 2 compacted files + 10 commits x 8). Each file costs at least one GET (Parquet readers usually fetch the
footer, then the column chunks they need), a planning entry and log metadata; object-store
requests take tens of milliseconds to first byte, so a million 1 MB files scan far slower than a
thousand 1 GB files holding the same bytes.
Targets are hundreds of MB per file (Iceberg's default target is 512 MB). The fixes: fewer
writer tasks or a repartition before the sink, longer checkpoint intervals for the lake path,
auto-compaction, and partitioning only by low-cardinality columns.

| Format | Commit primitive | Row-level changes | Distinctive features |
|---|---|---|---|
| **Delta Lake** | put-if-absent of the next log record | copy-on-write; deletion vectors | `txn` ids for streaming, Parquet checkpoints, Z-order, liquid clustering |
| **Apache Iceberg** | swap of the catalog's metadata pointer | copy-on-write or delete files (v2) | hidden partitioning, partition evolution, manifest pruning |
| **Apache Hudi** | a timeline of instants on storage | copy-on-write or merge-on-read | record-level indexes and upserts, incremental pulls |

**When not to use a lakehouse table:** single-row lookups and high-rate small updates (that is
an OLTP database or a KV store; each commit here is a file rewrite and a log record); sub-second
freshness (use a real-time OLAP store, section 16); and data one job writes and one job reads,
where plain partitioned Parquet with an atomic "success" marker is enough.

## 7. Event time vs processing time

**The problem.** A dashboard shows clicks per minute. A phone offline in a subway uploads 3
minutes of clicks at once; a restarted consumer replays 10 minutes of backlog in 20 seconds.
Bucketed by *arrival*, the subway minutes show a dip then a spike, and the replay a giant spike
that never happened. **Event time** is when the event happened (stamped by the producer);
**processing time** is when the operator sees it. Their difference is never constant:
`make_stream()` uses a 50 ms base, exponential jitter with a 200 ms mean, and 2% of clients
offline for 2-15 s.

![Event time vs processing time](images/event_vs_processing_time.svg)

**What to look at:** left, each dot is (event time, arrival time); with no delay all dots would
sit on the dashed diagonal. The dense band is the normal delay; the scattered dots far above are
stragglers. The red line is a 2 s watermark (section 9): dots left of it at a given processing
time arrived after the watermark had declared their time complete. Right, delays on a log scale:
**p50 = 195 ms, p99 = 10,189 ms** (p99: 99% of the delays are at or below it), a 50x gap, and the
tail is what every completeness decision is about. `./run stream_processing/stream` prints 10,486 ms
for the same 3,000 delays: when a percentile falls between two neighbouring values, one rule picks
one of them and the other takes a point in between, and only 30 delays lie above the p99, so
neighbours are far apart there. **2,006 of 3,000 events (67%)** arrive after an event with a newer
timestamp: out-of-order is the normal case.

`processing_time_windows()` buckets by arrival: **38 of 38** five-second windows get the wrong
count (a negative control in the check). Processing time is right only for metrics about the
pipeline itself (throughput, consumer lag). **Clock caveats:** device clocks are wrong; stamp
ingestion time at the first trusted server too, clamp future timestamps, and side-output absurdly
old events (see [`../replication/`](../replication/) on clocks).

## 8. Windows: tumbling, sliding, session

An unbounded stream has no end at which to aggregate; windows cut it along event time.
`TumblingWindows(size).assign(t)` returns the one window that starts at `t - t % size`;
`SlidingWindows` returns the size/slide windows covering `t`; `SessionWindows` returns a
proto-window `[t, t + gap)` and the operator merges overlapping ones per key.

![Tumbling, sliding and session windows](images/windows.svg)

**What to look at:** the same 56 events of one key, windowed three ways by `batch_windows()`.
Tumbling 5 s windows partition time. Sliding 10 s windows every 5 s overlap, so every event is in
**size/slide = 2** windows (two lanes): double the state and output. Sessions follow the data:
bursts separated by 2 s of silence give 4 sessions of 9.4, 7.3, 4.9 and 2.1 s; the last two touch
but do not merge because the gap between the events at 27.7 s and 29.7 s is just over 2 s.

| Window | State per key | Pros | Cons | Use when |
|---|---|---|---|---|
| Tumbling | 1 open (+ lateness) | simple, no double counting | a burst split at a boundary | billing, per-minute counts |
| Sliding | size/slide open | smooth moving aggregates | 1 h sliding by 1 s = 3,600 copies (use panes) | "last 5 min" alerts, rate limits |
| Session | one per active session | matches behaviour | unbounded for bots (cap it); merges retract results | user sessions, trips |
| Global + trigger | 1 | custom logic | you write the firing logic | running totals |

**Session merges retract.** A late event that lands in the gap between two already-fired
sessions merges them, so both old results are wrong: `_merge_session` emits a **retract** for
each before the merged result, and the sink must delete. With a deliberately short 300 ms
watermark and unlimited lateness, the check saw **91 fired sessions** merged and retracted, and
the final view still equals batch sessionization (956 sessions). **When not to use windows:**
per-event decisions (fraud on *this* payment) want keyed state with timers.

## 9. Watermarks: when is a window complete?

A **watermark** $W$ asserts "no more events with event time $< W$ are expected". Window
$[s, e)$ fires its on-time result once $W \ge e$. If producers write in time order per partition
(CDC, server logs), the minimum over partitions of the last timestamp is a *perfect* watermark;
with untrusted clients it is a *heuristic*, and some data arrives behind it. The usual heuristic
(Flink's `forBoundedOutOfOrderness`, and this module) waits a fixed time $D$ for late events. If the
newest event so far is from 14.0 s and $D$ = 2 s, then $W$ = 12.0 s: the window [5, 10) can close
and [10, 15) cannot. In general:

```math
W = \max(\text{event time seen so far}) - D
```

Rules the code implements: watermarks only move forward; **an operator with several inputs takes
the minimum** of its inputs' watermarks (`interval_join` and `temporal_join` use
`min(max_seen) - D`). So **one idle partition stalls every window of the job**; engines add an
*idleness timeout*. That is the most common "my Flink job stopped emitting" incident.

![Watermark delay: completeness vs latency](images/watermark_tradeoff.svg)

**What to look at:** share of events included in their window's on-time result vs how long after
the window's end it was emitted, 15,000 events per profile, 5 s windows. *Datacenter* (jitter
only): 98.90% at $D = 0$, 100% at $D$ = 500 ms for 0.61 s of latency: cheap. *Mobile* (2%
stragglers): 95.79% at $D = 0$ (0.13 s), 98.07% at 0.5 s (0.65 s), 98.47% at 2 s (2.14 s),
99.42% at 8 s, and 100% only at $D$ = 16 s (16.15 s of latency). The curve has a **knee**: the
body is cheap to wait for, the tail is not, and latency is almost exactly $D$.

**Choosing $D$:** export the histogram of `arrival - event_time`, set $D$ near the knee
(0.5-1 s here for 98%), and handle the tail with allowed lateness (section 10), not by delaying
every result 16 s. Billing-grade totals get a batch reconciliation anyway (section 15).

## 10. Triggers, allowed lateness, side outputs and accumulation

The Dataflow model (Akidau et al., VLDB 2015) asks **what** is computed, **where** in event time
(windows), **when** in processing time results are emitted (watermarks, triggers) and **how**
refinements relate (accumulation). `WindowOperator.process`, abridged:

```cpp
std::vector<Window> targets = windows.merging() ? _merge_session(ev) : windows.assign(ev.event_time);
std::erase_if(targets, [&](const Window& w) { return !live(w); });  // live: w.end + lateness > watermark
if (targets.empty()) side_output.push_back(ev);  // too late: every window it belongs to is gone
for (const Window& w : targets) {
    Acc& acc = state[ev.key][w];
    acc.count += 1;
    acc.sum += ev.value;
    if (w.end <= watermark) emit(Firing::Late, ev.key, w, ev.arrival);  // window already complete
    else if (early_every && ev.arrival - last_emission(ev.key, w) >= *early_every)
        emit(Firing::Early, ev.key, w, ev.arrival);
}
advance_watermark(ev.event_time - max_delay, ev.arrival);  // fires and purges
```

**On-time** firing when $W \ge e$; **early** speculative firings; **late** firings for events
within the **allowed lateness** $L$; once $W \ge e + L$ the state is deleted and later events go
to the **side output** (count it, alert on it, reconcile it; never drop silently). The check
recomputes, independently of the operator, which events must be dropped (`predict_late`) over 16
combinations of $D$, $L$ and window type: the side output matches **event for event** (455 of
24,000 dropped), the final view equals the spec, and every window's changelog reads
*early\* on-time late\** (4,451 early, 768 on-time, 321 late firings). The visual's changelog:

```
    t= 14.0 s  on_time  [ 0,10) = 6
    t= 15.0 s  late     [ 0,10) = 7      <- the event at 8.7 s arrived 6.3 s late
    t= 24.2 s  on_time  [10,20) = 4
    t= 26.0 s  late     [10,20) = 5
  side output: [6.0] s                   <- arrived at 25.0 s, after W passed 10 + 5 s
```

![Late events vs allowed lateness](images/late_vs_lateness.svg)

**What to look at:** left, share of 15,000 mobile events sent to the side output: **3.31%** with a
0.5 s watermark and no lateness, 0.66% with $L$ = 10 s, zero at 15 s (the longest delay here is
15.4 s). Right, the price: peak windows in state grow linearly with $D + L$, from **6** (3 keys x
2 open 1 s windows) to **66** at $L$ = 20 s. Why: a window that ends at $e$ is kept until event time
reaches $e + D + L$. So at any moment the ends of the kept windows lie within a span of
$\text{size} + D + L$, and a new window ends every slide:

```math
\text{open windows per key} \approx \frac{D + L}{\text{slide}} + \frac{\text{size}}{\text{slide}} = \frac{20.5}{1} + \frac{1}{1} = 21.5
```

A window is kept or not, so round up: 22 per key, and 3 x 22 = **66**, the measured peak.

With 10 million keys at 32 bytes per window, that is $10^7 \times 2 \times 32$ B = 640 MB at
$L = 0$ vs $10^7 \times 22 \times 32$ B ≈ 7 GB at $L$ = 20 s.

| Accumulation mode | Each firing carries | Sink must | Use for |
|---|---|---|---|
| Discarding | the delta since the last firing | add | additive stores |
| Accumulating (this module) | the full value so far | upsert by (key, window) | dashboard tables; idempotent on replay |
| Accumulating + retracting | full value plus a retraction of the previous | apply retractions | downstream re-aggregation, session merges |

**When not to allow lateness:** each second of $L$ is state for every key; if late data is rare
and a nightly reconciliation exists, a short $L$ plus a side output is cheaper.

## 11. Stateful operators and state backends

Every useful streaming operator is stateful: window accumulators, join buffers, fraud features
("payments in the last hour"), dedup sets. State must be partitioned, fast on every event,
sometimes larger than RAM, snapshotted, and redistributable when parallelism changes.

**Keyed state.** `keyBy(user_id)` partitions the stream exactly like a MapReduce shuffle, so each
operator instance owns its keys' state with no locks (`route(key, n_ops)` and `ops[op]` in
`checkpoint.hpp`). The cost: a shuffle before every keyed operator, and hot keys become
*permanent* hotspots.

| Backend | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| In-heap map (Flink `HashMapStateBackend`, this module) | objects in the process heap | fastest | bounded by RAM, GC pauses, full snapshots | a few GB per task |
| Embedded LSM (RocksDB: Flink, Kafka Streams, Samza) | serialized KV in a local LSM on SSD ([`../storage_engines/`](../storage_engines/)) | larger than RAM; **incremental checkpoints** upload only new SST files | serialization on every access; compaction CPU | large state, the default |
| Remote store (Cassandra, Bigtable, Redis) | an external database | unlimited, shared, queryable | a round trip per event; exactly-once depends on its idempotency | huge or externally queried state |

**Rescaling.** Flink hashes keys into a fixed number of **key groups** (the *max parallelism*)
and assigns ranges of them to tasks, so rescaling moves whole key groups, never single keys:
consistent hashing applied to state (see [`../partitioning/`](../partitioning/)). Choose max
parallelism up front. **TTL:** state never deleted grows forever (a dedup set of every ID, a
bot's endless session, unmatched join keys); every keyed state needs a TTL or watermark cleanup.

**Estimate it.** Counting clicks per `ad_id` per 1-minute window, 5 million active ads,
$D$ = 10 s, $L$ = 60 s: about $(10 + 60)/60 + 1 \approx 2.2$ windows per ad, so
$5 \times 10^{6} \times 2.2 \times 64\text{ B} \approx 700$ MB. Add "unique users per ad" as a dense
12 KB HyperLogLog per window and it becomes $5 \times 10^{6} \times 2.2 \times 12\text{ KB} \approx 130$ GB;
sparse HLL encodings bring it back down ([`../probabilistic/`](../probabilistic/)). The
aggregation you choose sizes the cluster.

## 12. Fault tolerance: checkpoints and exactly-once

**The problem.** A job has run for 40 days with 200 GB of state, it bills customers, and a
machine dies. You cannot rerun from the beginning, and you cannot lose or double-count. You need
a **consistent** snapshot of all operator state together with the exact input offsets it
reflects. If each operator snapshots whenever it likes, operator A's state may include event
1,000 while the saved source offset says 990: events 990-1,000 are counted twice on replay. A
consistent snapshot is a *cut* that every event is wholly before or wholly after: the distributed
snapshot problem solved by **Chandy and Lamport (1985)** with markers on every channel.

**Aligned checkpoint barriers** (Carbone et al. 2015, Apache Flink) specialise it to a DAG over a
replayable log:

```mermaid
sequenceDiagram
    participant C as Coordinator
    participant S0 as Source p0
    participant S1 as Source p1
    participant OP as Keyed operator
    participant K as Sink
    C->>S0: trigger checkpoint n
    C->>S1: trigger checkpoint n
    S0->>OP: save offset 120, then barrier n
    Note over OP: input p0 blocked<br/>records behind barrier wait
    S1->>OP: records still before barrier n
    S1->>OP: save offset 118, then barrier n
    OP->>OP: snapshot state, unblock p0
    OP->>K: barrier n
    K->>K: pre-commit transaction n
    K-->>C: ack n
    OP-->>C: ack n
    C->>K: checkpoint n complete, commit
```

1. Each source records its log offset and emits barrier $n$ into all outputs.
2. An operator with several inputs **aligns**: after barrier $n$ arrives on one input it stops
   reading that input until barrier $n$ arrived on all of them, then snapshots and forwards it.
3. The sink **pre-commits** epoch $n$'s output and acks; when every task acked, the checkpoint is
   complete and the sink **commits**.
4. On failure: restore all state from the last complete checkpoint, rewind sources to its
   offsets, abort open transactions, replay.

```cpp
// checkpoint.hpp, Pipeline::step_operator: barrier n arrived on input p (tracing left out)
op_barriers[op].insert(p);
if (static_cast<int>(op_barriers[op].size()) < n_sources) return;  // ready() stops reading input p while aligning
checkpoints[n].ops[op] = ops[op];
op_barriers[op].clear();
out[op].push_back(Barrier{n});
ack(n);
```

**Exactly-once state is not exactly-once output.** After a restore the operator re-emits
everything produced since the checkpoint. A **transactional sink** (two-phase commit: Kafka
transactions read with `read_committed`, staged files committed to a lakehouse table with a `txn`
id, section 6) publishes epoch $n$ only when checkpoint $n$ completes, at the cost of **output
latency = checkpoint interval**. An **idempotent sink** upserts by key (`upserts[{key, count}] = sum` here, `INSERT
... ON CONFLICT DO UPDATE`), low latency but only for deterministic outputs. A **direct append**
sink duplicates every replay: at-least-once, whatever the marketing says. One trap with a Kafka
transactional sink: pre-committed transactions wait for the checkpoint to complete, and if
recovery takes longer than the producer's `transaction.timeout.ms` the broker aborts them and
that epoch's output is lost (the broker caps the timeout with `transaction.max.timeout.ms`, 15
minutes by default), so size the timeout above your worst restart time
([`../messaging/`](../messaging/README.md#11-kafka-transactions-exactly-once-read-process-write) section 11).

![Exactly-once requires aligned snapshots and a cooperating sink](images/exactly_once.svg)

**What to look at:** 20 runs per bar with 1 or 2 crashes at random steps on a 450-record log.
Aligned barriers + transactional or idempotent sink: **0%** wrong. Without alignment (the
operator keeps reading inputs whose barrier passed, so its snapshot holds records the saved
offsets say were unread, and they are counted twice after replay): **90%** wrong with one crash,
100% with two. Aligned but appending directly: **95% / 100%**. Exactly-once is end-to-end:
snapshots, replayable source *and* sink. (The check: 15 runs each, 22 restores, about 84 records
replayed per run; 0/15 wrong for the good variants, 13/15 and 15/15 for the broken ones.)

![Checkpoint interval vs recovery work and overhead](images/checkpoint_interval.svg)

**What to look at:** a 900-record log, 12 crashes per point. A checkpoint every 320 records means
**176 records replayed per crash** and 3.3 checkpoints per 1,000 records; every 40 records,
**61 replayed** and 24.4. Below about 40 the replay stops falling (51 at an interval of 5) and the
checkpoint rate saturates near 30 per 1,000: a checkpoint cannot complete faster than barriers
travel through the **in-flight data** (here up to 64 records in bounded buffers), and one runs at
a time. The dotted line, interval/2, is what instant checkpoints would give. In production the
same floor is set by alignment time under backpressure (section 14).

**Recovery time:**

```math
T_{\text{recover}} \approx T_{\text{detect}} + T_{\text{restart}} + \frac{\text{state}}{\text{restore bandwidth}} + \frac{\lambda \cdot (\tfrac{I}{2} + T_{\text{down}})}{C - \lambda}
```

with interval $I$, input rate $\lambda$, capacity $C$ and outage $T_{\text{down}}$ (detect, restart and
restore). The last term is the catch-up: work to redo divided by the speed at which it shrinks. The
crash falls anywhere between two checkpoints, so on average half an interval ($I/2$) must be read
again, plus everything that arrived during the outage. New events keep arriving during the catch-up,
so only $C - \lambda$ of the capacity reduces the backlog. At 100k
events/s, $C$ = 150k/s, $I$ = 60 s, 30 s to detect and restart and 200 GB restored at 1 GB/s
(200 s): the backlog is $10^{5} \times (30 + 30 + 200) = 2.6 \times 10^{7}$ events, cleared at a
50k/s surplus in **520 s**, about 13 minutes of stale results. Levers: **headroom** (at 110k
capacity catch-up alone takes 2,600 s), local state recovery (restart on the host that still has
the state), and the interval.

| Approach | How exactly-once is achieved | Used by |
|---|---|---|
| Aligned barriers + 2PC sink | consistent snapshot of state and offsets; transactional output | Flink |
| Unaligned checkpoints | barriers overtake in-flight records, which are stored in the snapshot; no alignment stall | Flink (since 1.11) |
| Micro-batches | each batch is a deterministic job over an offset range logged ahead; idempotent commit per batch | Spark Structured Streaming |
| Transactions on the log | outputs and consumer offsets committed in one Kafka transaction; state in changelog topics | Kafka Streams |
| Per-record dedup | unique record IDs; state and outputs persisted per key before acking; replays deduplicated | Google MillWheel / Dataflow |

**When not to pay for it:** monitoring metrics tolerate at-least-once; transactional sinks add an
interval of latency and tie output to checkpoint health. Use exactly-once for money, billed
counts and audits.

## 13. Streaming joins

Joining unbounded streams naively means keeping both forever; practical joins are bounded by
time, and the watermark says when buffered rows can go.

| Join | Semantics | State | Example |
|---|---|---|---|
| **Interval** `interval_join` | same key and $l.t + lower \le r.t \le l.t + upper$ | each side until the watermark rules out matches | click within 10 min of an impression |
| **Temporal ("as of")** `temporal_join` | enrich with the table version valid at the event's *event time* | versions since the watermark | price an order at the rate at order time |
| Lookup | the table's *current* value at processing time | none (query a store) | profile enrichment when the table rarely changes |
| Changelog table | the table is a compacted CDC stream held in local state | the whole table, partitioned | Kafka Streams KStream-KTable |

With $W$ the minimum of the two inputs' watermarks, every future click has a time of at least $W$, and
it must be at most $l.t + upper$ to match an impression $l$. So an impression is useless once
$l.t + upper < W$, and is kept only while $l.t + upper \ge W$. The other side is the mirror image: a
right row is kept only while $r.t - lower \ge W$. The check joins
impressions with clicks 0-1,470 ms later under a 1 s bound: **7,949 pairs over 4 streams,
identical to nested loops**, with at most **120 of 934** events buffered. State is rate x
(window + $D$), not stream length.

The temporal join buffers each order until the watermark passes its time (so every update up to
it has arrived), then binary-searches the version list; old versions are garbage-collected (peak
**11** kept for 150 updates); 1,500 orders match brute force. The negative control
`lookup_join_now` uses the value current when the order *arrives*: **354 of 1,500 orders (23.6%)
mispriced**, and a replay would misprice them differently, breaking section 12's determinism.
**When not to join in the stream:** a small static side is better broadcast; a join window of
days is better done at query time or in batch.

## 14. Backpressure

**The problem.** A burst of 1,500 events/s for 20 s hits a job that processes 1,000/s. If every
operator accepts everything, 10,000 events pile up in memory; past the heap the job crashes,
restarts, replays a bigger backlog and crashes again. **Backpressure** makes a slow consumer slow
its producers: Flink's **credit-based flow control** lets a sender transmit only as many buffers
as the receiver has free, the pressure propagates hop by hop to the source, and the source simply
reads the log more slowly, leaving the backlog in the log as durable, visible **consumer lag**.
`checkpoint.hpp` does the same with bounded channels.

![Backpressure moves the backlog to the log](images/backpressure.svg)

**What to look at:** during the burst the unbounded queue (red) climbs at 500 events/s to
**10,000**. After it 800 events/s still arrive, so only 1,000 - 800 = 200/s clear the backlog, and
the queue needs 10,000 / 200 = 50 s to drain. With a 1,000-event buffer (blue) memory stays at
**900** and the backlog shows up as log lag (dashed, peak **9,100**). Both process the same total,
and the last burst event waits 10 s either way: 10,000 events are ahead of it, and 1,000 are served
per second. Backpressure
buys **bounded memory, no crash loop and a lag metric** to alert and autoscale on, not latency.

Under backpressure, buffers are full and aligned barriers queue behind them: 2 s checkpoints take
minutes or time out. Mitigations: smaller in-flight buffers (buffer debloating), unaligned
checkpoints, and fixing the bottleneck: the operator just downstream of the last backpressured
one, very often a skewed subtask at 100% while its siblings idle. Then scale out, then shed load.
Never "just add a bigger queue".

## 15. Lambda vs Kappa architecture

Early stream processors (Storm) were fast but approximate, so the **Lambda architecture**
(Nathan Marz) ran a batch layer recomputing exact views, a speed layer covering recent hours, and
a serving layer merging them. **Kappa** (Jay Kreps, 2014) argued that a stream processor with a
replayable log and correct state *is* a batch processor: to change logic, start a second job from
an old offset, let it catch up, switch readers.

```mermaid
flowchart LR
    subgraph LAMBDA["Lambda"]
        L1["Log"] --> B1["Batch layer<br/>exact, hours late"]
        L1 --> SP1["Speed layer<br/>fast, approximate"]
        B1 --> M1["Serving: merge views"]
        SP1 --> M1
    end
    subgraph KAPPA["Kappa"]
        L2["Log with long retention"] --> J1["Stream job v1"]
        L2 -->|"replay from offset 0"| J2["Stream job v2"]
        J1 --> T1[("Table v1")]
        J2 --> T2[("Table v2, swap when caught up")]
    end
```

| | Lambda | Kappa |
|---|---|---|
| Code paths | two, must agree (they drift) | one |
| Correctness | batch eventually fixes the speed layer | needs exactly-once, event time, determinism |
| Reprocessing | rerun batch | replay the log: retention and catch-up capacity |
| Use when | numbers that need batch reconciliation anyway | logic changes often, replay affordable |

Most companies run a hybrid: one *codebase* (Beam, Flink SQL, Spark) executed in streaming mode
for the present and batch mode for backfills and reconciliation.

## 16. Use cases, approximate streaming and choosing an engine

| Use case | Windows / state | Latency | Exactly-once? |
|---|---|---|---|
| Ad click aggregation ([`../interviews/18-ad-click-aggregator.md`](../interviews/18-ad-click-aggregator.md)) | tumbling 1 min per ad, dedup by click ID | seconds | yes (billing), plus batch reconciliation |
| Fraud detection | per-card velocity features in keyed state with timers | < 100 ms per event | for features |
| Metrics ([`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md)) | 10 s-1 min rollups with mergeable sketches ([`../observability/`](../observability/)) | seconds | no |
| Surge pricing ([`../interviews/12-ride-hailing.md`](../interviews/12-ride-hailing.md)) | sliding supply/demand per geo cell ([`../search_geo/`](../search_geo/)) | seconds | no, recomputed continuously |
| Trending ([`../interviews/08-typeahead.md`](../interviews/08-typeahead.md)) | sliding windows, heavy hitters | minutes | no |

**Approximate streaming.** Exact distinct counts and top-K need unbounded state; sketches give
bounded state with known error and they **merge** across windows and partitions: count-min,
HyperLogLog, Space-Saving, t-digest/DDSketch (in [`../probabilistic/`](../probabilistic/)).

**Serving the results.** A stream job's output is only as useful as the store that answers
queries on it. Pre-aggregated, keyed results (a count per ad per minute) go to a KV store with
idempotent upserts by (key, window). Ad-hoc slicing ("clicks by country and device for this
campaign, last 6 h") goes to a **real-time OLAP** store (Apache Druid, Apache Pinot, ClickHouse)
that ingests straight from the log, indexes columns and answers in tens to hundreds of ms; Uber's
case below uses Pinot. The trade-off: pre-aggregate in the stream (cheap queries, fixed
dimensions, the job must change for every new question) vs aggregate at query time (flexible,
but every query scans raw rows). Late and corrected results need a store that supports upserts
or segment replacement; an append-only store double-counts every late firing in accumulating mode
(section 10), so use discarding mode with an additive store or upserts.

| Engine | Model | Strengths | Watch out for |
|---|---|---|---|
| Apache Flink | true streaming, checkpoints, RocksDB state | event time, large state, low latency, SQL | operating state and upgrades |
| Kafka Streams | a library in your service; changelog topics | no cluster; exactly-once with Kafka transactions | Kafka in and out only |
| Spark Structured Streaming | micro-batches | one API for batch and stream | latency of a micro-batch (seconds) |
| Cloud Dataflow / Apache Beam | the Dataflow model, portable | managed autoscaling, full trigger model | portability layer complexity |

## 17. Case studies

### Google MapReduce: making thousands of machines usable by everyone

- **Context:** Google in the early 2000s: crawls, indexes and logs at terabyte-to-petabyte
  scale on clusters of commodity PCs with frequent failures.
- **Problem:** every team was writing its own ad-hoc distributed program to handle partitioning,
  shuffling, failures and slow machines.
- **What they did:** the programming model of section 2 (map, partition, sort, reduce,
  combiners) and the fault tolerance of section 3: re-execution of failed tasks, re-execution of
  completed map tasks on failed machines, atomic output renames, backup tasks. `mapreduce.hpp` is
  a toy version. The paper reports a 1 TB sort taking 44% longer with backup tasks disabled, and
  the production indexing system being rewritten as a sequence of MapReduce jobs.
- **Trade-off / what it cost:** every intermediate result goes to disk; multi-stage and
  iterative jobs are slow, which motivated Spark and later Google's FlumeJava and Dataflow.
- **Lesson for your interviews:** "Make tasks deterministic and idempotent, and fault tolerance
  becomes re-execution; the shuffle and the slowest task decide the job time."
- **Source:** Dean & Ghemawat, "MapReduce: Simplified Data Processing on Large Clusters", OSDI 2004.

### Google MillWheel and the Dataflow model: correctness for unbounded, out-of-order data

- **Context:** Google's streaming pipelines (ads, anomaly detection) needed exact, low-latency
  results over out-of-order events.
- **Problem:** "streaming = approximate, batch = correct" (the Lambda mindset) was too costly.
- **What they did:** MillWheel introduced low watermarks computed across the pipeline, per-key
  persistent state, and exactly-once via unique record IDs, deduplication and checkpointed
  ("strong") productions (section 12's last table row). The Dataflow model generalised it into
  what / where / when / how: windows, watermarks, triggers, accumulation and retraction modes
  (sections 8-10, `WindowOperator`). It became Cloud Dataflow and Apache Beam.
- **Trade-off / what it cost:** per-record dedup and persistence cost storage writes per
  record; the model is powerful but has a real learning curve.
- **Lesson for your interviews:** "Completeness, latency and cost are knobs; watermarks and
  triggers let me choose per use case instead of choosing batch vs stream."
- **Source:** Akidau et al., "MillWheel: Fault-Tolerant Stream Processing at Internet Scale",
  VLDB 2013; Akidau et al., "The Dataflow Model", VLDB 2015.

### LinkedIn Samza: local state with a changelog

- **Context:** LinkedIn built Kafka, and needed stateful processing on top of it at the scale of
  its activity streams.
- **Problem:** querying a remote database for every event was too slow and overloaded the
  database; in-memory state was lost on failure.
- **What they did:** each task keeps its state in a local embedded store (RocksDB), and every
  state write is also sent to a compacted Kafka **changelog** topic; on failure the state is
  rebuilt from the changelog, and host affinity restarts a task where its local state still
  exists (section 11's backend table, section 12's local recovery).
- **Trade-off / what it cost:** restoring large state from a changelog can be slow; the
  guarantee described in the paper is at-least-once processing.
- **Lesson for your interviews:** "Co-locate state with the computation, partitioned the same
  way as the input, and make the log the source of truth for state too."
- **Source:** Noghabi et al., "Samza: Stateful Scalable Stream Processing at LinkedIn", VLDB 2017.

### Twitter: from Lambda (Summingbird, Storm) to Heron

- **Context:** Twitter computed real-time counts (impressions, engagements) with Storm and the
  same metrics in batch with Hadoop.
- **Problem:** two codebases for one metric; Storm's architecture made debugging, resource
  isolation and scaling hard at Twitter's size.
- **What they did:** Summingbird let engineers write one Scala program that ran on both Storm
  and Hadoop and merged the results: Lambda with a single codebase (section 15), relying on
  associative aggregations (monoids), the same property that makes combiners legal (section 2).
  Heron replaced Storm with a process-per-task design and backpressure (section 14).
- **Trade-off / what it cost:** two execution systems still had to be run and kept consistent.
- **Lesson for your interviews:** "If aggregations are associative, the same logic can run as
  batch, stream, combiner or sketch merge."
- **Source:** Boykin et al., "Summingbird", VLDB 2014; Kulkarni et al., "Twitter Heron: Stream
  Processing at Scale", SIGMOD 2015.

### Uber: real-time data infrastructure behind pricing and dispatch

- **Context:** Uber's marketplace (dynamic pricing, ETAs, fraud, dashboards) depends on
  location and trip events processed within seconds.
- **Problem:** many teams needed streaming results without each running their own pipeline.
- **What they did:** a shared stack of Kafka for transport, Flink for stream processing (with a
  SQL layer so analysts can write jobs), and Apache Pinot for real-time OLAP; surge pricing is
  among the documented use cases, aggregating supply and demand per geographic cell (section 16).
- **Trade-off / what it cost:** a platform team operating multi-tenant Kafka and Flink at very
  large scale; freshness vs cost trade-offs per use case.
- **Lesson for your interviews:** "At company scale, streaming is a platform: log, compute and
  serving store, with self-serve SQL on top."
- **Source:** Fu & Soman, "Real-time Data Infrastructure at Uber", SIGMOD 2021.

### Alibaba: Flink for Singles' Day

- **Context:** Alibaba's real-time GMV dashboards, recommendations and risk control during the
  11.11 shopping festival, one of the largest traffic peaks of any commerce platform.
- **Problem:** exact real-time aggregates and very large keyed state at peaks that Alibaba has
  publicly described as on the order of billions of records per second (about 2.5 billion/s on
  Double 11 2019 and 4 billion/s in 2020, per Alibaba Cloud's blog posts).
- **What they did:** standardised on Apache Flink (an internal fork, Blink, later merged back
  upstream), with RocksDB state and incremental checkpoints (sections 11-12); Alibaba acquired
  Flink's original company, data Artisans, in 2019.
- **Trade-off / what it cost:** enormous investment in the engine itself (state backend,
  scheduling, SQL) to make it operable at that scale.
- **Lesson for your interviews:** "Large keyed state with incremental checkpoints is what lets
  exactly-once streaming survive extreme peaks; plan headroom for catch-up."
- **Source:** Alibaba and Apache Flink community talks and blog posts (Flink Forward, 2017-2020);
  Alibaba Cloud blog, "See the Impressive Technologies behind This Year's Double 11", 2019.

### Netflix Keystone: a self-serve streaming platform

- **Context:** Netflix routes operational and product events from its services to analytics,
  search and monitoring systems; the 2018 post describes trillions of events and petabytes of
  data a day (talks from the same year cite about 3 trillion events and 12 PB a day).
- **Problem:** hundreds of teams needed routing, filtering and simple transformations without
  operating Kafka and Flink themselves.
- **What they did:** Keystone: Kafka for transport plus Flink-based routing and processing jobs
  provisioned declaratively, with per-job isolation (one job's backpressure does not stall
  others).
- **Trade-off / what it cost:** a platform team, plus the discipline of schemas and per-tenant
  quotas.
- **Lesson for your interviews:** "Isolate tenants: one slow consumer must not backpressure
  everyone."
- **Source:** Netflix Technology Blog, "Keystone Real-time Stream Processing Platform", 2018.

### Databricks Delta Lake and Netflix Iceberg: ACID tables on object stores

- **Context:** Databricks customers kept large Parquet tables on S3; Netflix kept its
  analytics warehouse in Hive tables on S3. The Delta paper reports deployment at thousands of
  Databricks customers processing exabytes of data per day.
- **Problem:** a table defined by "whatever a directory listing returns" gave readers partial
  results during writes, left corrupt tables when jobs failed, made concurrent writers clobber
  each other, and made query planning wait on listing millions of objects (S3 listing was also
  eventually consistent until December 2020).
- **What they did:** both moved the table's definition into metadata on the object store itself
  (section 6). Delta Lake: an ordered log of JSON actions with Parquet checkpoints, committed
  with put-if-absent (and a small coordination service on S3, which then lacked it), giving
  serializable writes, time travel, `txn` ids for exactly-once streaming, data skipping and
  Z-order. Iceberg, started at Netflix and an Apache top-level project since 2020: immutable
  metadata files and manifests with per-file statistics, committed by swapping a catalog pointer,
  with hidden partitioning. `lakehouse.hpp` implements the Delta commit path and the pointer swap.
- **Trade-off / what it cost:** optimistic concurrency fails under same-partition contention;
  every table needs compaction, snapshot expiry and vacuum jobs; a commit costs round trips to
  the store, so the commit rate is bounded by store latency and writers must batch rows into
  commits.
- **Lesson for your interviews:** "On an object store the table is the log, not the directory:
  atomic commit of a file list by put-if-absent or compare-and-swap, snapshots for readers, and
  compaction as a first-class job."
- **Source:** Armbrust et al., "Delta Lake: High-Performance ACID Table Storage over Cloud Object
  Stores", VLDB 2020; Apache Iceberg table specification (iceberg.apache.org).

### Outage: the Amazon Kinesis event in us-east-1 (November 2020)

- **Context:** Kinesis Data Streams is the event log under many AWS services, including
  CloudWatch, Cognito and EventBridge.
- **Problem:** adding capacity to the Kinesis front-end fleet pushed each front-end server over
  an operating-system thread limit, because every front-end server kept a thread per other
  front-end server to share the shard map. Front-end servers could not build the shard map;
  Kinesis failed, and with it dependent services, including CloudWatch metrics; AWS also reported
  trouble posting updates to its own Service Health Dashboard.
- **What they did:** removed the added capacity and restarted the fleet slowly (fast restarts
  would overload it again); follow-ups included larger servers (fewer front-end peers, so fewer
  threads each), alarms on thread consumption, and cellularising the front-end fleet.
- **Trade-off / what it cost:** many hours of degraded service across multiple AWS services.
- **Lesson for your interviews:** "The log under your stream jobs is a shared dependency: know
  what depends on it (including your monitoring), cap per-node fan-out, and plan a slow,
  staged recovery."
- **Source:** AWS, "Summary of the Amazon Kinesis Event in the Northern Virginia (US-EAST-1)
  Region", November 2020.
- **Full analysis:** [`case_studies/postmortems.md`, incident 12](../case_studies/postmortems.md#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25): timeline, contributing factors and every fix.

## 18. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Batch vs stream | picks Flink because "real-time" | asks who acts on the result and how fast; streams only that path | designs one codebase and one log for both, with batch reconciliation of billed numbers |
| Time and completeness | uses processing time or a fixed watermark | sets $D$ from the measured delay distribution, adds lateness and a side output | defines the correctness contract per consumer (preview vs final numbers) and how corrections propagate downstream |
| Exactly-once | "the engine is exactly-once" | names the source, snapshot and sink requirements and picks transactional vs idempotent sinks | asks where duplicates are *acceptable* to buy latency, and audits the end-to-end path including the clients |
| Failure and recovery | relies on restarts | sizes checkpoint interval, state restore and catch-up headroom for an RTO | makes recovery a tested, rehearsed path (replay drills, state migrations, backfills) |
| Cost | sizes for average load | sizes for peak plus catch-up, chooses aggregations by state cost | trades freshness for money explicitly (a 1 s vs 1 min SLO can be a 5x cost difference) and kills pipelines nobody reads |
| Org | owns a job | builds a shared platform with schemas and quotas | sets the data contracts between producing and consuming teams so schema changes cannot break the stream |

- **The question behind the question.** "Design an ad click aggregator" is really "how do you get
  numbers that are fast *and* billable?". The principal answer separates a low-latency preview
  path (approximate, at-least-once is fine) from the billing path (exactly-once or batch
  reconciliation), instead of forcing one system to be both.
- **Headroom is the hidden cost.** Catch-up after an outage takes
  $\lambda T_{\text{down}} / (C - \lambda)$ (section 12). Divide top and bottom by $C$ and write
  $\rho = \lambda / C$ for the utilisation: $T_{\text{down}} \cdot \rho/(1-\rho)$. That is 2.3x the outage
  at 70% utilisation and 5.7x at 85%, so the same outage clears 2.4x faster at 70%. Run any stream
  job with a recovery SLO at 70% utilisation or below, i.e. with a capacity of at least 1 / 0.7 = 1.43
  times the arrivals, and say so in the cost estimate.
- **Logic changes are the real failure mode.** Machines fail rarely; deployments change logic
  weekly. A change to a windowing or keying rule needs a state migration or a replay. Design
  for replay from day one: long log retention or tiered storage, versioned output tables, a
  switch-over procedure (Kappa reprocessing).
- **State is a database you did not mean to build.** 2 TB of keyed RocksDB state needs the
  same care as a database: capacity planning, schema evolution of state, backups (savepoints),
  and an owner.
- **Correctness contracts age.** A dashboard built on $D$ = 2 s and no lateness becomes the
  source of a finance report three years later. Write down the completeness contract
  (on-time %, lateness, side-output handling) next to the table schema.
- **Blast radius.** One shared Kafka cluster and one shared Flink cluster are efficient until
  one tenant's backlog or state explosion stalls everyone (Netflix and the Kinesis outage in
  section 17). Isolate by cell or by tenant tier for anything business-critical.
- **The table format is a platform decision, not a library choice.** Every engine that reads or
  writes the lake (Spark, Flink, Trino, the warehouse) must speak it, the catalog holding table
  pointers becomes a tier-0 dependency, and compaction, snapshot expiry and vacuum become
  platform jobs with SLOs. Choose by the engines you must support in three years, and remember
  that "delete this user" means rewriting files and vacuuming time travel away (section 6).

## 19. Practical tips, debugging and common interview mistakes

- **No output at all?** Check the watermark first: an idle partition, a source with no data,
  or one bad future timestamp (which pushes $W$ far ahead and then makes *everything* late)
  breaks event time. Export the current watermark and `now - watermark` per operator.
- **Counts too low?** Count the side output; compare against a batch recount of the same hour.
  Clock skew on devices and too-small $D$ are the usual causes.
- **Checkpoints timing out?** Look for backpressure and skew (one subtask at 100%). Alignment
  time grows with in-flight buffers; unaligned checkpoints or smaller buffers help, fixing the
  bottleneck helps more.
- **State growing without bound?** A missing TTL, a session window for a bot, or a join key
  that never matches. Graph state size per operator.
- **Duplicates downstream?** The sink is not transactional or not idempotent, or consumers read
  uncommitted data (`read_uncommitted` on a transactional Kafka topic).
- **Lake queries slow, or concurrent jobs failing with conflicts?** Count files per partition and
  their median size (the small-file problem: compact), check whether predicates hit the
  clustering columns (data skipping), and look for two jobs updating the same partition
  (optimistic concurrency: make the predicates disjoint or serialize those writers).
- **Interview mistakes:** saying "exactly-once" without naming the sink; using processing time
  for business metrics; forgetting late data and the reconciliation path; keying by a hot key
  (country, ad network) without pre-aggregation; no estimate of state size; no answer for "how
  do you fix a bug in last week's numbers?" (replay or batch backfill).

## 20. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What is the difference between event time and processing time? Give a case where processing
   time gives a wrong business answer.
   <details><summary>Answer</summary>

   Event time is when the event happened (stamped by the producer); processing time is when the
   operator sees it. Delay varies, so bucketing by processing time misplaces events: a phone
   uploading 3 minutes of clicks after a tunnel, or a consumer replaying a 10-minute backlog in
   20 s, produces dips and fake spikes. In this module processing-time windows got 38 of 38
   five-second windows wrong. Use processing time only for metrics about the pipeline itself.

   **Follow-up:** Device clocks are wrong by minutes; now what? — Stamp an ingestion time at the
   first trusted server and window on it, or clamp event time to within a tolerance of it,
   keeping the device time as an attribute. Side-output events whose device time is absurdly far
   from ingestion time and alert on the skew distribution, because one far-future timestamp can
   drag the watermark ahead.

   </details>
2. [Senior] Walk through a MapReduce word count, naming every phase and where data is written.
   <details><summary>Answer</summary>

   Split input into M pieces. Map emits (word, 1), partitions by `hash(word) mod R`, sorts each
   partition and (optionally) combines, writing R sorted runs to the mapper's local disk. Each
   reducer fetches its run from all M mappers (the shuffle), merges the sorted runs, calls reduce
   once per word, and writes its output to a temp file in the distributed file system, renamed
   atomically on success.

   **Follow-up:** The output is right but the job is 3x slower than expected; where is the time?
   — Usually the shuffle: bytes moved across the network, spills when sort buffers are too
   small, and the slowest reducer. Measure shuffle bytes and spill counts per task and the
   reducer input sizes; a combiner, compressed map output and a skew fix are the levers.

   </details>
3. [Senior] When is a combiner legal, and why must the partitioner be deterministic?
   <details><summary>Answer</summary>

   A combiner runs the reduction on the map side, so it needs an associative and commutative
   reduce (sum, count, max; mean carried as (sum, count); not median): each mapper then ships at
   most one record per key per reducer, 18,000 -> 1,327 shuffled records (93% less) here. The
   partitioner must send every value of a key to one reducer: with a hash that is salted per
   process, two mappers route a key differently and each reducer emits a partial result (the negative control: all
   140 words wrong). Use CRC32/Murmur with fixed seeds.

   **Follow-up:** You need a median or a distinct count; can a combiner still help? — Not with
   raw values, but yes with mergeable summaries: a KLL or t-digest sketch for quantiles,
   HyperLogLog for distinct counts. Merging sketches is associative, so the combiner merges
   them; you trade exactness for a bounded error. HyperLogLog's standard error is 1.04/√m for m
   registers: 1.04 / 128 = 0.8% with m = 16,384, so about two estimates in three land within 0.8% of
   the truth.

   </details>
4. [Senior] How does MapReduce tolerate a worker dying after its map tasks completed?
   <details><summary>Answer</summary>

   Map outputs live on the worker's local disk, so they are lost with it. The master marks those
   completed map tasks as idle and re-executes them elsewhere; reducers that have not yet fetched
   from them read the new copy. Completed reduce tasks are not re-run because their output is in
   the replicated file system. This works only because tasks are deterministic.

   **Follow-up:** What if the master itself dies? — In the original paper the master was a
   single point of failure and the job was simply aborted and rerun, which is rare with one
   master per job. Because inputs are immutable and outputs commit atomically, a full rerun is
   correct, only slow; later schedulers add high availability or checkpoint the driver's state.

   </details>
5. [Senior] What is a straggler, and how do backup tasks help? When don't they?
   <details><summary>Answer</summary>

   A task on a slow machine that finishes long after the rest. Near the end of the job, the master
   launches duplicate copies of in-progress tasks and takes the first to finish. In the simulation
   (100 workers, 5% machines 5x slow) job time fell from 14.93 to 11.02 task-times; the paper
   reports 44% longer sort time without backups. They do not help when the slowness is data skew
   (the backup has the same oversized input) or when tasks have external side effects.

   **Follow-up:** The backup copy is just as slow as the original; what does that tell you? —
   The problem is the input, not the machine: a skewed key or a pathological record. Split the
   hot key (salting, adaptive skew-join splitting) or quarantine the record; more speculation
   only burns capacity.

   </details>
6. [Senior] Narrow vs wide dependencies in Spark: why do they matter?
   <details><summary>Answer</summary>

   Narrow: each child partition depends on a bounded set of parent partitions (map, filter), so
   operators pipeline in memory and a lost partition is recomputed from one parent. Wide: a child
   depends on all parents (groupByKey, join), forcing a shuffle and a stage boundary, and a lost
   partition may require recomputing many parents, which is why shuffle files are persisted.

   **Follow-up:** After a failure, recomputing a 100-iteration lineage takes longer than the
   job. What do you change? — Checkpoint the RDD to reliable storage every N iterations to
   truncate the lineage, choosing N so checkpoint cost balances expected recomputation, and keep
   shuffle files outside executors (an external shuffle service) so losing one executor does not
   rerun upstream stages.

   </details>
7. [Senior] Compare sort-merge, broadcast hash and co-partitioned joins.
   <details><summary>Answer</summary>

   Sort-merge shuffles both sides by key and joins in reducers: works for any sizes but pays a full
   shuffle and suffers from hot keys. Broadcast ships the small side to every task: no shuffle of
   the big side and immune to skew, but the small side must fit in memory (Spark's default
   threshold is 10 MB). Co-partitioned join needs no shuffle if both inputs already share
   partitioning function and count.

   **Follow-up:** The broadcast side has grown to 200 MB and executors run out of memory.
   Options? — Every executor holds a full copy, so raising the threshold only moves the cliff.
   Prune the small side first (filter, project columns), or bucket both tables on the join key
   for a shuffle-free sort-merge join, or accept a shuffle hash join; also watch the broadcast
   timeout.

   </details>
8. [Staff] A join job's last reducer takes 3x longer than the others. Diagnose and fix.
   <details><summary>Answer</summary>

   Classic key skew: check reducer input sizes or the top keys (null, a bot, a celebrity). Fixes:
   filter junk keys, broadcast the small side, salt hot keys (replicate the small-side row S times,
   spread the big side over S salts: max/mean fell from 3.54 to 1.92 here), or turn on adaptive
   skew handling (Spark AQE). Backup tasks will not help.

   **Follow-up:** You do not know the hot keys in advance and they change every hour. Now what?
   — Detect them at runtime: sample keys or keep a heavy-hitters sketch during the map phase and
   salt only those, or let adaptive query execution split oversized shuffle partitions from
   map-output statistics. In streaming, two-phase aggregation (local pre-aggregate, then global)
   absorbs shifting hot keys without naming them.

   </details>
9. [Senior] Define a watermark. How is the bounded-out-of-orderness watermark computed?
    <details><summary>Answer</summary>

    A watermark W is the processor's assertion that no more events with event time < W are
    expected; windows ending at or before W can fire. Bounded out-of-orderness:
    W = max event time seen - D. It is monotonic, and an operator with several inputs uses the
    minimum of its inputs' watermarks.

    **Follow-up:** One client sends events stamped a year in the future. What happens, and how
    do you defend? — With W = max seen - D, one such event pushes the watermark a year ahead,
    every window fires and everything after it is late. Clamp event time to ingestion time plus
    a tolerance, generate watermarks per partition and take the minimum, and side-output
    outliers instead of letting them move W.

    </details>
10. [Staff] Your Flink job stopped emitting results, but input is flowing. What do you check first?
    <details><summary>Answer</summary>

    The watermark. An idle or empty partition holds the minimum watermark back so no window ever
    fires; fix with an idleness timeout. Also check for events with timestamps far in the future
    (they advance W and make everything else late), a stuck source, and checkpoint failures when a
    transactional sink only publishes on checkpoint completion.

    **Follow-up:** You add an idleness timeout, and late data appears when the idle partition
    wakes up. Why? — While it was excluded, the watermark advanced past its time, so its first
    events are behind W and count as late. Set the timeout above normal quiet gaps, give enough
    allowed lateness, or have sources emit periodic watermarks or heartbeats so idleness is
    never guessed.

    </details>
11. [Staff] How do you choose the watermark delay D? Quantify the trade-off.
    <details><summary>Answer</summary>

    Measure the delay distribution and set D near its knee, handling the tail with allowed
    lateness. In this module's mobile stream (p50 195 ms, p99 ~10 s): D = 0 gave 95.8% on-time
    completeness at 0.13 s latency, D = 0.5 s gave 98.1% at 0.65 s, and 100% needed D = 16 s.
    Latency is roughly D, so every second of D delays every result.

    **Follow-up:** A mobile network outage fattens the delay tail for an hour; does your fixed D
    still work? — No: on-time completeness drops during the outage, then a burst of late events
    arrives afterwards. Alert on the on-time ratio and side-output rate, keep allowed lateness
    plus a reconciliation for the tail, or estimate D online from a delay percentile with a cap
    on how far latency may grow.

    </details>
12. [Staff] What are allowed lateness and a side output? What does lateness cost?
    <details><summary>Answer</summary>

    Allowed lateness L keeps a window's state for L after the watermark passes its end, so late
    events update it and emit a refined (late) firing. After W >= end + L the state is deleted and
    later events go to the side output for counting, alerting or batch reconciliation. Cost: state
    grows with (D + L)/slide windows per key: 6 to 66 windows here as L went 0 to 20 s.

    **Follow-up:** Product asks for one day of allowed lateness on a 10-million-key job with
    1-minute windows. What does it cost, and what do you offer instead? — About 1,440 open
    windows per key: 10⁷ x 1,440 x 32 B ≈ 460 GB of state. Offer a short L plus a side output
    feeding a late-data correction job (or the nightly batch) that writes deltas to the same
    table.

    </details>
13. [Senior] Tumbling, sliding and session windows: when would you use each, and what is the state cost?
    <details><summary>Answer</summary>

    Tumbling for non-overlapping periodic aggregates (billing per minute): one window per event.
    Sliding for moving aggregates ("last 5 min, every 10 s"): size/slide windows per event, so a 1 h
    window sliding by 1 s needs pane-based aggregation. Session for activity bursts separated by a
    gap: one per active session, but sessions merge and need retractions, and a bot needs a cap.

    **Follow-up:** A 24-hour window sliding every minute for 10 million users: how do you make
    it affordable? — Aggregate once per 1-minute pane (1,440 panes per key) and compute each
    window from panes: for invertible aggregates (sum, count) add the new pane and subtract the
    expired one; for max/min use a pane tree or a monotonic deque. Each event updates one pane,
    not 1,440 windows.

    </details>
14. [Senior] Explain accumulating, discarding and retracting modes.
    <details><summary>Answer</summary>

    Discarding: each firing emits only the delta since the last; the sink adds. Accumulating:
    each firing emits the full value; the sink upserts. Accumulating and retracting: also retract
    the previous value, needed when downstream re-aggregates or when session windows merge (91
    retractions in the check when late events merged fired sessions).

    **Follow-up:** Downstream sums every firing into an append-only store. Which mode, and why?
    — Discarding: each firing is a delta, so the sum of all firings is the final value;
    accumulating would double-count every refinement. Add retractions when downstream regroups
    by something that can change, such as merged sessions.

    </details>
15. [Staff] Describe aligned checkpoint barriers. Why is alignment needed?
    <details><summary>Answer</summary>

    Sources record their log offsets and inject barrier n; operators with multiple inputs stop
    reading an input once its barrier arrives until all inputs delivered barrier n, then snapshot
    and forward it. Alignment ensures the snapshot contains exactly the records before the
    barrier on every input, consistent with the saved offsets. Without it, post-barrier records
    are in the state and replayed again: 90-100% of crashed runs were wrong here.

    **Follow-up:** Alignment takes minutes under backpressure; what are your options and their
    costs? — Unaligned checkpoints let barriers overtake in-flight buffers, which are stored in
    the checkpoint: they complete fast but are larger and slower to restore. Buffer debloating
    shrinks in-flight data; fixing the bottleneck (often one skewed subtask) removes the cause.

    </details>
16. [Senior] "Flink is exactly-once, so my output has no duplicates." Correct this.
    <details><summary>Answer</summary>

    Flink's checkpoints give exactly-once *state*. After a restore, outputs produced after the
    checkpoint are emitted again; the outside world sees them once only if the sink is
    transactional (2PC, committed on checkpoint completion, readers use read_committed) or
    idempotent (keyed upserts of deterministic values). A plain append sink is at-least-once: 95%
    of crashed runs duplicated output here.

    **Follow-up:** The sink is a REST API that is not idempotent. Can you still get exactly-once
    effects? — Only by adding idempotence: send a deterministic idempotency key (job, key,
    window or epoch) the API deduplicates on, or write intents to a transactional outbox table
    and let a separate deliverer call the API with those keys. Otherwise it is at-least-once and
    someone downstream must deduplicate.

    </details>
17. [Staff] Transactional vs idempotent sink: trade-offs?
    <details><summary>Answer</summary>

    Transactional: no visible duplicates for any operator logic, but results are invisible until
    the checkpoint commits, so output latency is about the checkpoint interval, and stuck
    checkpoints stall output. Idempotent: low latency and simple, but requires deterministic
    outputs with stable keys, and readers can see results that a replay will rewrite identically.

    **Follow-up:** Checkpoints fail for 20 minutes. What does each sink type do? —
    Transactional: no new output becomes visible, so consumers see stale data, and Kafka
    transactions older than their timeout are aborted and their output lost. Idempotent: output
    keeps flowing, and after recovery 20 minutes are replayed and rewritten with the same
    values. Either way, alert on checkpoint age as a freshness signal.

    </details>
18. [Staff] Estimate recovery time for a job at 100k events/s with 150k/s capacity, 60 s checkpoints,
    200 GB state.
    <details><summary>Answer</summary>

    Detect + restart ~30 s, restore 200 GB at ~1 GB/s = 200 s, plus on average 30 s since the last
    checkpoint: backlog = 100k x 260 s = 26M events, cleared at a 50k/s surplus in 520 s. About 13
    minutes of stale output. Levers: headroom (at 110k capacity catch-up takes 2,600 s), local state
    recovery, shorter intervals.

    **Follow-up:** Your RTO is 2 minutes. What changes? — The 200 s restore alone breaks it: use
    local recovery (task-local state copies), incremental checkpoints, more parallelism so each
    task restores less, and much more catch-up headroom; or run a hot standby job and fail over
    to its output. You are usually buying the RTO with about 2x compute.

    </details>
19. [Staff] Design a stream-stream join of impressions and clicks. How is state bounded?
    <details><summary>Answer</summary>

    Key both by impression ID (or ad + user), interval join with click time in [impression,
    impression + 10 min]. Buffer each side; drop an impression once W > its time + 10 min and a
    click once W > its time (no future impression can match). State is rate x (window + D):
    in the check at most 120 of 934 events were buffered, with output equal to nested loops.

    **Follow-up:** Clicks can arrive up to 24 hours late from offline devices. Does the interval
    join still work? — Buffering impressions for 24 h + D makes state rate x 24 h. Since
    impressions are immutable, store them in a KV store keyed by impression id with a 24 h TTL
    and look each click up, or join the late tail in batch; keep the streaming join for the
    on-time majority.

    </details>
20. [Staff] Why is a lookup join against the current table value wrong for pricing orders?
    <details><summary>Answer</summary>

    It uses the value current at processing time, not at the order's event time: late orders get a
    newer price and replays give different answers (non-deterministic, which also breaks exactly-
    once). A temporal join buffers orders until the watermark passes and uses the version valid at
    event time; the processing-time lookup mispriced 23.6% of orders here.

    **Follow-up:** The rate table changes twice a day. Do you still have to buffer every order?
    — Orders wait only until the rates stream's watermark passes them; if that stream is quiet,
    an idleness timeout or periodic watermarks from its source keep it moving, so the cost is
    about order rate x D of buffered orders. If the business accepts it, a processing-time
    lookup plus a nightly re-pricing of mispriced orders is the cheaper alternative.

    </details>
21. [Staff] What is backpressure and what does it do to checkpoints?
    <details><summary>Answer</summary>

    A slow consumer making its producers slow down (bounded buffers, credit-based flow control)
    instead of buffering without limit, so the backlog moves to the durable log as consumer lag
    (peak in-memory queue 10,000 vs 900 here). Barriers queue behind full buffers, so aligned
    checkpoints slow down or time out; unaligned checkpoints and buffer debloating mitigate.

    **Follow-up:** Lag keeps growing with backpressure on, and adding parallelism does not help.
    Why? — One subtask is saturated by a hot key while its siblings idle, and more parallelism
    cannot split a key; or the bottleneck is an external sink. Fix with salting or two-phase
    aggregation, async I/O with bounded concurrency, or batched sink writes.

    </details>
22. [Principal] Lambda vs Kappa: which would you choose for an ad click aggregator, and why?
    <details><summary>Answer</summary>

    A Kappa-style streaming path (Flink with exactly-once, idempotent upserts into OLAP) for
    minute-level numbers, plus a daily batch reconciliation over the raw log for billing, since
    advertisers are invoiced on audited numbers. That is a pragmatic hybrid: one logic definition
    run in both modes, not two hand-written codebases.

    **Follow-up:** Reconciliation and the stream disagree by 2% every day. Which number do you
    bill, and what do you do about the gap? — Bill the batch number over the complete log; the
    stream is a preview. Break the gap down by cause (lateness, duplicates, filters, time zones)
    and publish it as a metric with a target; if it is systematic, fix the stream (more
    lateness, dedup) rather than explaining it every month.

    </details>
23. [Staff] How does a Delta or Iceberg table commit atomically on S3, and what happens when two jobs
    write the same partition at once?
    <details><summary>Answer</summary>

    Data files are written first under unique names (invisible). The commit is one atomic step:
    Delta creates log record r + 1 with put-if-absent; Iceberg compare-and-swaps the catalog's
    pointer to a new metadata file. The loser reads the winning commit: if it does not touch what
    the loser read or deleted, the loser retries at the next version without rewriting data (the
    check's appenders lost 1,338 races this way and lost no commit); if it does (two UPDATEs of
    one partition, an UPDATE vs a compaction of its files), the operation re-executes on the new
    snapshot. Under WriteSerializable blind appends conflict only with a schema or protocol change. A plain PUT of a "latest"
    pointer instead kept only 40 of 150 commits.

    **Follow-up:** Twenty jobs update the same partition every minute and keep failing with
    conflicts. What do you change? — Optimistic concurrency degrades under contention (4.3
    re-executions per commit at 16 writers in section 6). Make the writes disjoint (finer
    partitions, explicit predicates), funnel that partition's updates through one writer, or
    turn updates into appends with merge-on-read deletes compacted later.

    </details>
24. [Principal] Your streaming revenue numbers differ from finance's batch numbers by 0.3%.
    How do you approach it?
    <details><summary>Answer</summary>

    First define which is the source of truth (usually batch over the complete log). Then measure
    the gap by cause: late events in the side output, events past lateness, duplicates from a
    non-idempotent sink, clock skew, timezone or window boundary differences, filtering
    differences. Make the contract explicit (preview vs final), publish the on-time completeness
    metric, and automate the daily reconciliation with an alert threshold.

    **Follow-up:** Finance demands that real-time numbers equal the final ones. How do you
    respond? — Completeness is a function of time, so real-time numbers are provisional by
    definition. Offer a contract instead: for example 99.5% complete within 5 minutes and final
    at T+1 day, label dashboards provisional until finalised, and show the measured gap.

    </details>
25. [Principal] You must change the keying of a stateful job with 2 TB of state, without
    downtime. Plan it.
    <details><summary>Answer</summary>

    State keyed by the old key cannot simply be reused. Start a new job version that reads from an
    old offset (or bootstraps state from a batch job over the table history), let it catch up in
    parallel writing to a new versioned output, compare outputs for a period, then switch readers
    and retire the old job. Budget for double compute during catch-up, log retention covering the
    replay window, and a rollback path.

    **Follow-up:** The log keeps only 7 days, but the new keying needs a year of history. Now
    what? — Bootstrap the new job's state from a batch job over the lake's copy of the events
    (Flink's State Processor API can write a savepoint), then start the stream from the log
    offset the batch covered. That needs the lake and the log to share a well-defined cut point,
    which is worth designing in from day one.

    </details>
26. [Principal] Every team will write batch and streaming output into one shared lakehouse. What do you
    decide up front, and what hurts in year three?
    <details><summary>Answer</summary>

    Up front: one table format and catalog that every engine you need can read and write; an owner
    per table; compaction, snapshot expiry and vacuum as a managed service with SLOs, not per-team
    cron jobs; guardrails for streaming writers (commit cadence, file sizes, no high-cardinality
    partitions); schema evolution rules; catalog access control; and a retention policy that
    reconciles time travel with deletion. Year three: small files and metadata on tables nobody
    compacts, orphan files, partition schemes that no longer match queries, engines disagreeing on
    protocol features, and contention on a few hot tables.

    **Follow-up:** A GDPR erasure arrives for a user present in 4 years of data. How do you
    comply? — A row-level DELETE rewrites (or marks with deletion vectors) every file holding
    the user, and the old files remain reachable through time travel until vacuum or snapshot
    expiry removes them, so both must run within the deadline. Clustering by user limits the
    files touched; per-user encryption keys (crypto-shredding) avoid rewrites entirely.

    </details>

## 21. Exercises

1. **Break the shuffle.** In `run_map_task` (`mapreduce.hpp`), delete the `std::stable_sort` line.
   Predict which checks fail and why (hint: `merge_runs` assumes sorted runs and `reduce_groups`
   only groups neighbours with equal keys, so reduce runs several times per word), and what
   happens to the combiner's 93% saving. Then restore it and let `stable_hash` return
   `std::hash<std::string>{}(repr(key))`: explain why nothing fails in one process, and why it
   could on a real cluster.

   <details><summary>Observed</summary>

   Six checks fail, all in section 1: "word count == Counter over the whole corpus", "combiner:
   same output, far less shuffle" (the saving collapses from 93% to 26%: it now combines only
   *adjacent* equal words within each unsorted map bucket), "worker deaths + flaky tasks: output
   unchanged", "inverted index == brute force", "reduce-side join == nested-loop join; broadcast
   join == nested-loop join" and "salting the 4 hottest keys: same rows, flatter reducers".
   Every one shuffles through `run_map_task`. With `std::hash` the check still passes, because one
   process has one hash function; on a cluster, machines with another standard library, or with a
   salt per process, would send the same word to different reducers.

   </details>

2. **Break the join cleanup.** In `interval_join` (`stream.hpp`), change the condition that drops a
   left event from `l.event_time + upper < wm` to `l.event_time < wm`. Predict which pairs go
   missing and what happens to the peak buffered count while the join check fails. State the correct
   retention rule for both sides from section 13.

   <details><summary>Observed</summary>

   Exactly one check fails: "interval join (click within 1 s after impression) == nested loops"
   (impressions are evicted while clicks up to `upper` later could still match them), and its
   peak buffered count *drops* from 120 to 95 events: less state, wrong answer.

   </details>

3. **Break the snapshot.** In `Pipeline::step_source` (`checkpoint.hpp`), save `offsets[p] + 1`
   instead of `offsets[p]` as the checkpoint offset. Predict what happens on replay and which checks
   fail. (The check also needs three to four times as long; explain why from the stopping rule in
   `Pipeline::run`.) Separately, make `Pipeline::step_sink` publish rows at pre-commit time instead
   of staging them, and explain why that changes nothing in this topology (who acks last?) but would
   duplicate output with several parallel sink instances.

   <details><summary>Observed</summary>

   Two checks fail: "aligned barriers + transactional sink: exactly-once after crashes" and
   "aligned barriers + idempotent sink: exactly-once after crashes", each in 15/15 runs: one
   record per partition per checkpoint is never re-read after a restore. "no crash" still
   passes, but slowly: `Pipeline::run` stops only when the last checkpoint's offsets equal the log
   lengths, which `+ 1` makes impossible, so every run checkpoints until `max_steps` (18,083
   checkpoints in the no-crash run; the whole check took 2.4 s of CPU time instead of 0.7 s).
   Publishing at pre-commit time fails no check: the only sink is the last task to ack, so its
   pre-commit and the completion of the checkpoint are the same moment.

   </details>

4. **Break the commit.** In `Transaction::conflict_with` (`lakehouse.hpp`), delete the
   `ConcurrentDeleteRead` and `ConcurrentDeleteDelete` rules. Predict which section-6 checks fail.
   Why are two racing UPDATEs of one partition still caught (which rule fires first?), and which
   race now slips through? Why does the "snapshot reads stay consistent" check still pass?

   <details><summary>Observed</summary>

   Three checks fail: "Serializable: ... == serial replay in log order", "time travel: every
   version == serial replay of its log prefix" and "WriteSerializable: == serial replay with
   unseen blind appends moved later". Two UPDATEs still conflict through ConcurrentAppend,
   because each adds `dataChange` files to the partition the other read; an UPDATE racing a
   compaction does not, since compaction adds `dataChange=false` files, so both the rewritten
   rows and the compacted copy survive as duplicates. Readers still see exactly the version they
   started from: the log is consistent, it just records a wrong history.

   </details>

5. **Idle partitions.** Add per-source watermarks to `interval_join` with an idleness timeout:
   a source that has sent nothing for `idle_ms` of processing time is excluded from the minimum.
   Add a check with one input that goes silent. Success: without the timeout, **0** pairs are
   emitted after the silence starts; with it, the output equals nested loops for the non-idle
   period and each pair is emitted at most `idle_ms` + the join bound later than before.
6. **Unaligned checkpoints.** In `checkpoint.hpp`, let a barrier overtake buffered records and
   store those in-flight records in the snapshot (to be re-injected on restore). Success: the
   exactly-once lines of check section 4 still pass, and at a checkpoint interval of 5 records
   the replay per crash falls from the aligned floor of **51** (checkpoint-interval figure)
   to below **25**, towards the dotted interval/2 line.
7. **Merge-on-read deletes.** Add a `DELETE ... WHERE id IN (...)` to `lakehouse.hpp` that writes
   a deletion-vector action (file path + deleted row ids) instead of rewriting the file, make
   `table_rows` apply it, and make `optimize` purge it. Success: over 20 random delete sets the
   rows equal copy-on-write deletes; deleting 1 row from a 1,000-row file writes 1 row id instead
   of rewriting 999 rows; and a deletion vector racing an UPDATE of the same file fails with
   ConcurrentDeleteRead (it logically removes and re-adds that file).
8. **Retracting mode for tumbling windows.** Add an accumulation-mode parameter to
   `WindowOperator` (discarding / accumulating / retracting) and a check that a downstream sum
   over all windows equals the batch total in each mode with the right sink logic. Success:
   equal totals in all three modes on the check's out-of-order streams, and a negative control:
   summing every firing in *accumulating* mode overcounts whenever a window fires late (> 0).
9. **Smarter speculation.** Implement LATE-style speculation in `simulate_makespan`: estimate
   each running task's time left from its progress rate and back up the one with the longest
   estimate, capped at 10% of workers. Reference, the current policy (it knows each copy's
   finish time, an oracle), mean of seeds 0-9 for 1,000 tasks on 100 workers: **10.66 / 11.06 /
   12.50** task-times at 1% / 5% / 20% slow machines (11.43 / 15.03 / 15.85 without backups).
   Success: LATE within 5% of the oracle at every point, and you report its duplicated work.
10. **Incremental checkpoints.** Record which keys changed since the last checkpoint and snapshot
    only those (plus a periodic full snapshot). Success: recovery stays exactly-once (check
    section 4), and on a Zipf(1.0) stream over 10,000 keys the incremental snapshot holds about
    the distinct keys touched: **~75 / ~510 / ~2,800** keys for 100 / 1,000 / 10,000 records
    between checkpoints, versus 10,000 for a full snapshot (about 130x, 20x and 3.6x smaller).
11. **Design: an ad click aggregator.** 1M clicks/s peak, per-ad counts per minute visible within
    30 s, billing-grade daily totals, dedup of retried clicks. Write a one-page design using the
    [`../principal/`](../principal/) templates: keys, windows, D and L, state estimate,
    checkpointing, sink, reconciliation, cost. Compare with
    [`../interviews/18-ad-click-aggregator.md`](../interviews/18-ad-click-aggregator.md).

    Success criteria:
    - State and dedup estimates with arithmetic, within 2x of this reference: window state ≈ 1M
      active ads × 3 open one-minute windows (2 min allowed lateness) × ~64 B ≈ **~190 MB**
      (section 11); dedup state ≈ 1M/s × 600 s window × 16 B per click id ≈ **9.6 GB** raw,
      20-30 GB in RocksDB with overhead, so keyed and spread over the job's parallelism.
    - Names the preview-vs-billing trade-off: what is at-least-once and fast, what is
      exactly-once or reconciled in batch, and the agreed gap between them.
    - States \$/month with the arithmetic (brokers, compute, storage, OLAP), within 2x of
      interview 18's ~\$40k/month or explaining the difference.
    - Gives catch-up time after a 10-minute outage (section 12's formula): 600M clicks of backlog
      drained at 50% headroom (0.5M/s spare) take **~20 minutes**, at 20% headroom ~50 minutes;
      plus a rollback plan for a bad logic deploy (versioned output tables, replay from offsets).
    - Scores >= 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
12. **Design: surge pricing.** Supply and demand per H3 cell, refreshed every 10 s with a 2 min
    sliding window, in 50 cities. Estimate state and throughput, handle hot cells (a stadium
    exit), and decide what happens to prices when the stream job is down for 5 minutes.

    Success criteria:
    - Event rate and state size from stated assumptions, every multiplication shown, within 2x
      of this reference: 50 cities × 20,000 online drivers pinging every 4 s = 250,000 pings/s,
      plus ~1,000 demand events/s per city = 50,000/s, so **~300,000 events/s**; ~2,000 active
      resolution-8 cells (~0.74 km² each) per city = 100,000 cells × 12 panes × 2 counters × 8 B
      ≈ **19 MB** of state: memory is trivial, throughput and hot cells are the problem.
    - Uses panes (12 x 10 s) rather than 12 overlapping window copies, and names the hot-cell
      fix (two-phase aggregation) and what it costs.
    - Defines the 5-minute-outage behaviour: last-known-good prices with a staleness cap and
      decay to a neutral multiplier, the blast radius (which cities, which riders) and how the
      job catches up (90M events of backlog at 2x capacity drain in ~5 minutes).
    - States compute \$/month with arithmetic (at an assumed ~50,000 events/s per core: 6 cores,
      12 with 2x headroom, plus a standby) and a rollback plan for a pricing-logic change.

## 22. Resources

- Dean & Ghemawat, "MapReduce: Simplified Data Processing on Large Clusters", OSDI 2004.
- Zaharia et al., "Resilient Distributed Datasets", NSDI 2012; Zaharia et al., "Improving
  MapReduce Performance in Heterogeneous Environments" (LATE), OSDI 2008.
- Akidau et al., "MillWheel: Fault-Tolerant Stream Processing at Internet Scale", VLDB 2013.
- Akidau et al., "The Dataflow Model", VLDB 2015; Akidau, Chernyak & Lax, *Streaming Systems*,
  O'Reilly 2018.
- Chandy & Lamport, "Distributed Snapshots: Determining Global States of Distributed Systems",
  ACM TOCS 1985.
- Carbone et al., "Lightweight Asynchronous Snapshots for Distributed Dataflows", 2015,
  [arXiv:1506.08603](https://arxiv.org/abs/1506.08603); Carbone et al., "State Management in
  Apache Flink", VLDB 2017.
- Armbrust et al., "Structured Streaming", SIGMOD 2018; Armbrust et al., "Lakehouse", CIDR 2021.
- Armbrust et al., "Delta Lake: High-Performance ACID Table Storage over Cloud Object Stores",
  VLDB 2020, [PVLDB 13(12)](https://www.vldb.org/pvldb/vol13/p3411-armbrust.pdf); the Delta
  transaction log protocol (`PROTOCOL.md` in the delta-io/delta repository) and the Delta Lake
  "Concurrency control" and "Table utility commands" (VACUUM) documentation.
- Apache Iceberg table specification and "Reliability" documentation,
  [iceberg.apache.org](https://iceberg.apache.org/spec/).
- Noghabi et al., "Samza: Stateful Scalable Stream Processing at LinkedIn", VLDB 2017.
- Kulkarni et al., "Twitter Heron: Stream Processing at Scale", SIGMOD 2015; Boykin et al.,
  "Summingbird", VLDB 2014.
- Fu & Soman, "Real-time Data Infrastructure at Uber", SIGMOD 2021.
- Jay Kreps, "Questioning the Lambda Architecture", O'Reilly Radar, 2014.
- Martin Kleppmann, *Designing Data-Intensive Applications*, O'Reilly 2017, chapters 10-11.
