# Databases: data models, indexes, transactions and isolation, built from scratch

This folder builds the parts of a database that decide whether your system is fast and whether
it is *correct*: a toy query engine that counts every page it touches (sequential, index, bitmap
and index-only scans, four join algorithms), a multi-version (MVCC) store with five isolation
levels including PostgreSQL-style snapshot isolation and serializable snapshot isolation (SSI), a
strict two-phase-locking engine with deadlock detection, a brute-force serializability oracle
that judges every interleaving, and contention and connection-pool simulators. No PostgreSQL, no
MySQL, no ORM: you see every line, and every cell of the isolation tables below is *measured*.

> **Prerequisite:** [`../storage_engines/`](../storage_engines/) (pages, B+trees, the WAL),
> Little's law and Erlang C from [`../estimation/`](../estimation/) (sections 5 and 7).
>
> **Used by:** [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md),
> [`../interviews/17-payment-system.md`](../interviews/17-payment-system.md),
> [`../interviews/26-hotel-reservation.md`](../interviews/26-hotel-reservation.md),
> [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md),
> [`../interviews/11-file-sync.md`](../interviews/11-file-sync.md),
> [`../interviews/13-proximity-service.md`](../interviews/13-proximity-service.md),
> [`../interviews/21-leaderboard.md`](../interviews/21-leaderboard.md). Next:
> [`../caching/`](../caching/), [`../partitioning/`](../partitioning/),
> [`../replication/`](../replication/), [`../consensus/`](../consensus/).

<!-- maths -->
> **Maths for this module:** [Percent and percentage points](https://github.com/aman1117/math/blob/main/notation/README.md#percent-and-percentage-points) (selectivity) · [Straight lines](https://github.com/aman1117/math/blob/main/functions/README.md#straight-lines) (what a plan costs) · [Independence and when it fails](https://github.com/aman1117/math/blob/main/probability/README.md#independence-and-when-it-fails) (why the planner guesses wrong) · [Reachability and cycles](https://github.com/aman1117/math/blob/main/graphs/README.md#reachability-and-cycles) (serialisable or not) · [Invariants](https://github.com/aman1117/math/blob/main/logic_proof/README.md#invariants) (write skew) · [Many servers and pooling](https://github.com/aman1117/math/blob/main/queueing/README.md#many-servers-and-pooling) (connection pools) · [Orders: permutations and factorials](https://github.com/aman1117/math/blob/main/counting/README.md#orders-permutations-and-factorials) (join orders). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#databases).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `scheduler.hpp` | The harness. A transaction is a coroutine that sends statements (`co_await read(k)`, `write(k, v)`, `scan(lo, hi)`, `increment(k, d)`, `read_for_update(k)`) and gets each answer back. `run()` interleaves them, lets blocked statements wait, breaks wait-for cycles (`find_cycle`) by aborting the youngest. `find_serial_order` is the **oracle**: does any serial order of the committed transactions reproduce every read and the final state? `random_history` makes random tests. |
| `mvcc.hpp` | `MVCCStore`: version chains, visibility for READ UNCOMMITTED, READ COMMITTED, InnoDB-style REPEATABLE READ, SNAPSHOT (PostgreSQL REPEATABLE READ, first-updater-wins) and SERIALIZABLE (SSI: rw-antidependency edges from key and range reads, pivot detection); row locks; `vacuum()`. |
| `twopl.hpp` | `LockManager` (S/X, upgrades, range locks, wait-for graph, `detect_deadlock`) and `TwoPLStore` (strict 2PL, undo log); the options `short_read_locks`, `range_locks` and `locking` switch parts of it off for negative controls. |
| `anomalies.hpp` | 13 scripted interleavings on 6 engines: 9 anomalies (dirty write ... read-only anomaly) and 4 fixes, one of which fails under SI; `matrix()` measures the anomaly table, `documented()` is the expected one. |
| `contention.hpp` | Closed-loop simulator (8 clients, hot rows, retries): throughput, aborts, blocking, deadlocks and **lost increments** for 2PL, SI, SSI, READ COMMITTED (± `FOR UPDATE`); the long-transaction bloat experiment. |
| `query_plan.hpp` | Heap pages, a B+tree-shaped `Index`, `seq_scan` and `index_scan` (index, bitmap or index-only) counting sequential and random page reads, the planner (`estimate`, `choose_plan`, Cardenas' formula), composite column order, nested-loop / hash / sort-merge / index nested-loop joins. |
| `pooling.hpp` | M/M/c simulation of a connection pool, Erlang C, session vs transaction pooling. |
| `scheduler.cpp`, `mvcc.cpp`, `twopl.cpp`, `anomalies.cpp`, `contention.cpp`, `query_plan.cpp`, `pooling.cpp` | The programs: each one demonstrates the header with the same name. |
| `isolation_visual.cpp` | Terminal walkthrough: one lost update, write skew and double booking under several engines, statement by statement, with versions, locks, aborts, SSI edges and the verdict. |
| `transactions_check.cpp` | 34 checks vs the oracle: anomaly table == documented, 250 random histories, lost updates, locks, vacuum, negative controls, contention. ~2 s. |
| `query_check.cpp` | 18 checks: access paths == full scan, page I/O == formulas, planner choice, composite rules, joins, Little's law and Erlang C, a rule-based-planner negative control. < 1 s. |
| `make_figures.cpp` → `images/` | The 8 figures of this README, computed from the code above (~5 s). |

### Suggested order

1. Read sections 1–3, then run `./run databases/query_plan` and find the row where the planner
   switches from the index to the sequential scan.
2. Read sections 4–5 and run `./run databases/anomalies`: the anomaly table, measured.
3. Run `./run databases/isolation_visual` (Enter between scenarios).
4. Read sections 6–9 with `mvcc.hpp` and `twopl.hpp` open; run `./run databases/mvcc` and
   `./run databases/twopl`.
5. Run `./run databases/transactions_check` (~2 s): every claim so far, against the oracle.
6. Read section 10 and run `./run databases/contention` (~2 s).
7. Read section 11, run `./run databases/pooling` and `./run databases/query_check`.
8. Read sections 12–15, then answer the interview questions out loud (16) and do the exercises (17).

Redraw the pictures with `./run databases/make_figures` (~5 s). Run everything from the repo root;
`./run` builds a program first if it needs to. On Windows, type `.\run.ps1` instead of `./run`.
There is no library to install, and every run is seeded: you get the numbers printed here.

**Symbols, for looking back.** Each one is explained where it first appears.

| Symbol | Meaning |
|---|---|
| $N$ | rows of a table, or entries of its index; in section 10, the number of hot rows |
| $E$ and $F$ | entries per leaf page, and children per internal page, of a B-tree (section 2) |
| $P$ and $m$ | pages of a table, and rows that match a query (section 2) |
| $s$ | selectivity, the share of the rows that a query returns (sections 2–3); in section 8, the time of a snapshot |
| $\lvert L \rvert$ and $\lvert R \rvert$ | number of rows of the left and of the right input of a join (section 3) |
| $h$ | height of a B-tree: pages read from the root to a leaf (section 3) |
| $\lambda$ (lambda) and $W$ | arrivals per second, and the seconds that each one holds a connection (section 11) |
| $a$ and $c$ | connections busy on average (the $L$ of Little's law), and connections in the pool (section 11) |

---

## 1. Data models: pick the shape of your queries, not a brand

**The problem.** Every database is a bet on which questions will be asked of the data. When the
bet is wrong you pay forever: joins in application code, secondary indexes bolted onto a store
that cannot keep them consistent, or a migration of billions of rows.

| Model | Storage | Strong at | Weak at | Examples |
|---|---|---|---|---|
| **Relational** (PostgreSQL, MySQL) | rows, B-tree indexes, SQL, ACID | ad-hoc queries, joins, constraints, multi-row transactions | horizontal write scaling (section 12) | ledgers, orders, inventory |
| **Document** (MongoDB, `jsonb`) | a JSON tree per record | whole-aggregate access, evolving schemas | many-to-many relations, joins | catalogs, profiles |
| **Wide-column** (Cassandra, Bigtable) | partition key + sorted clustering key, LSM | huge write rates, ordered scans in a partition | secondary indexes, cross-partition transactions | messages per channel, device time series |
| **Key-value** (DynamoDB, Redis) | value per key (+ sort key) | predictable fast lookups at any scale | anything not keyed by the primary key | sessions, carts, idempotency keys |
| **Graph** (Neo4j; Meta's TAO is a graph API and cache over sharded MySQL) | nodes, edges | multi-hop traversals | bulk aggregation, sharding a dense graph | social graphs, fraud rings |
| **Time-series** (Prometheus, TimescaleDB) | (series, time, value), compressed | append-heavy, range aggregates | updates, high cardinality | metrics ([`../observability/`](../observability/)) |
| **Search** (Elasticsearch) | inverted index | full-text, facets | being the system of record | [`../search_geo/`](../search_geo/) |

Three rules: (1) **start relational unless you can name the query it cannot serve**: one
PostgreSQL primary on a large machine sustains on the order of tens of thousands of transactions
per second and terabytes of data, and Instagram, Notion and Figma all started there (section 13).
(2) **Model wide-column/KV tables backwards from each query**: partition key = what you look up
by, sort key = the order you want back, e.g. `PRIMARY KEY ((channel_id, bucket), message_id)` for
chat ([`../interviews/06-chat-system.md`](../interviews/06-chat-system.md)); "all messages by user
X" then needs a second table. (3) **Every extra store is another backup, failover and runbook**,
plus a consistency problem between stores (usually CDC, [`../messaging/`](../messaging/)).

**Normalization vs denormalization.** Normalize (each fact once) so an update touches one row and
constraints hold; denormalize (copy a fact next to its reader) when a hot read path cannot afford
the join. Copying the customer's *current* name into every order means one rename becomes N
writes or stale copies (the *price at purchase time* is a different fact, so storing it is
correct modelling). Rule: **denormalize only derived, read-mostly data, and own the code that keeps
copies in sync** (trigger, CDC consumer, fan-out job;
[`../interviews/05-news-feed.md`](../interviews/05-news-feed.md) is denormalization at scale).
**Not relational:** append-only firehoses without updates or joins, >100k simple keyed
writes/s, blobs ([`../blob_storage/`](../blob_storage/)), full-text search.

## 2. Indexes: from "read every page" to "read four pages"

**The problem.** The `orders` table in `query_plan.hpp` has 100,000 rows in 1,000 heap pages.
`WHERE amount < 10` without an index reads all 1,000 pages to find 8 rows. An index is a sorted
copy of some columns plus a pointer to the row (PostgreSQL: the tuple id; InnoDB secondary
indexes: the primary key), organized as a B+tree ([`../storage_engines/`](../storage_engines/)).

**Height.** One root page points to 200 pages below it, these point to 200 × 200 = 40,000 pages,
and those to 8,000,000. So count how many times you must multiply by 200 until every leaf page is
reached: that is what $\log_{200}$ (rounded up) means. With $N$ entries in the index, $E$ entries
per leaf page and $F$ children per internal page (the fan-out),

```math
\text{height} = 1 + \left\lceil \log_F \left\lceil \frac{N}{E} \right\rceil \right\rceil
```

where $\lceil x \rceil$ rounds up and the 1 is the leaf level. `btree_height` uses $E = F = 200$.
100,000 entries fill 500 leaves; one multiplication reaches only 200, two reach 40,000, so the height
is 1 + 2 = 3. A billion entries fill 5,000,000 leaves and need three: height **4**. The top levels stay
cached: 1–2 disk reads per lookup.

**Cost.** `query_plan.hpp` charges 1 per sequential page and 4 per random page (PostgreSQL's
default `seq_page_cost` and `random_page_cost`). **Selectivity** is the share of the rows that a
query returns; the smaller it is, the more an index helps. Measured on the 100,000-row table:

| selectivity | rows | seq scan | index scan (random column) | bitmap scan | index scan (correlated column) | planner picks |
|---|---|---|---|---|---|---|
| 0.01% | 8 | 1,000 | 44 | 44 | 12 | bitmap (tie) |
| 0.10% | 104 | 1,000 | 428 | 396 | 16 | bitmap scan |
| 0.50% | 507 | 1,000 | 2,035 | 1,598 | 22 | seq scan |
| 1% | 1,022 | 1,000 | 4,098 | 2,509 | 29 | seq scan |
| 20% | 19,884 | 1,000 | 79,444 | 4,111 | 314 | seq scan |

The first row by hand: 3 index pages from the root to a leaf, then 8 rows on 8 different pages, are
11 random reads, cost 44. An uncorrelated index pays one random heap read per match, so with $m$
matching rows it wins only while

```math
m \cdot \text{random\_page\_cost} < \text{pages} \cdot \text{seq\_page\_cost}
\quad\Rightarrow\quad 4m < 1000
\quad\Rightarrow\quad m < 250 \text{ rows} = 0.25\%
```

The 0.25% is not a constant of nature: it comes from 100 rows per page, $m/N < (1/4)/100 = 1/400$.
With 10 wide rows per page the limit would be 2.5%. `query_check.cpp` measures the crossover at 49
rows on a 200-page table (formula: 50). **On a table like this a secondary index stops paying at a
fraction of a percent of the rows** (SSDs lower `random_page_cost`, the shape stays).

![Index vs scan cost](images/index_vs_scan.svg)

**What to look at:** single points are measured, dotted lines are the planner's formulas. The red
index scan on the random `amount` column crosses the flat black seq scan at ~0.25% and ends 400×
above it. The orange bitmap scan (sort row ids, read each page once) flattens at ~4× the scan
because there are only 1,000 pages to hit. The green index on `created_day`, which follows insertion
order, finds matches on consecutive pages and beats the scan up to about 66% selectivity: for a
share $s$ of the rows it costs about $14 + 1500 s$ (500 $s$ leaf pages and 1,000 $s$ table pages, read
in order), which is less than 1,000 while $s < 0.657$. Purple index-only scans never touch the heap.
*Correlation*, not just selectivity, decides (PostgreSQL keeps a per-column `correlation` statistic
for this).

**How many pages do random rows touch?** Fewer than one page per row, because some rows share a
page: 200 random rows on 200 pages touch about 127 pages. For $m$ rows on $P$ pages, one row misses
a given page with probability $1 - 1/P$, and all $m$ rows miss it with probability $(1 - 1/P)^m$. So
the page is hit with probability $1 - (1 - 1/P)^m$, and with $P$ pages the average number of pages
touched is **Cardenas' formula** $P(1 - (1 - 1/P)^m)$. It is the orange dotted line, and the
measurements of `query_check.cpp` agree with it to 0.2%. You will meet it again in
[`../partitioning/`](../partitioning/) and [`../replication/`](../replication/).

**Composite indexes.** `(customer_id, created_day)` is sorted by customer, then day. For
`customer_id = 4242 AND created_day IN [100, 400)` it seeks to `(4242, 100)` and examines exactly
the 4 matching entries (cost 28). `(created_day, customer_id)` can seek only on the day range and
examines all 30,000 entries in it (cost 177). Rules (`seek_plan` in `query_plan.hpp`): **leftmost
prefix** (a query on `created_day` alone cannot seek `(customer_id, created_day)`: all 20,000
entries examined in `query_check.cpp`), and **equality columns first, then at most one range
column**.

![Composite index column order](images/composite_order.svg)

**What to look at:** left, the right order (green) examines exactly the rows returned (dotted, at
most ~10) while the wrong order (red) examines 100 entries per day of window, 100,000 for the full
range: four orders of magnitude. Right, the wrong order is still cheaper than a scan because it
never reads the heap for non-matching entries, which is why the mistake survives until the table
grows.

**Covering and partial indexes.** A covering index holds every column the query needs
(`INCLUDE`), enabling an index-only scan: one customer's amounts cost 12 vs 68 with heap fetches.
PostgreSQL still checks the visibility map and visits pages not marked all-visible, so it works
best on well-vacuumed tables. A partial index (`WHERE status = 'pending'`) indexes only the rows a
hot query needs: ideal for queue-like tables.

**The write cost.** Each index is one more B-tree descent, dirty leaf and WAL record per insert
(6 secondary indexes ≈ 7 page modifications instead of 1). In PostgreSQL an update writes a new
row version at a new location, so *every* index gets a new entry unless it is a HOT (heap-only
tuple) update: no indexed column changed and the version fits on the same page (a key point of
Uber's 2016 post, section 13). **Justify every index with a named query; drop the ones
`pg_stat_user_indexes` shows are never scanned.** Do not index columns with few distinct values that
are queried alone (each of the 5 values of `status` returns about 20% of the table), rarely-read
write-heavy tables, or tiny tables.

## 3. Query execution: plans, statistics and joins

**The problem.** SQL says *what*, not *how*; one query with three joins has dozens of plans whose
costs differ by orders of magnitude. The planner (System R's cost-based optimizer, Selinger et al.
1979, is still the template) estimates each step's row count from statistics (histograms,
distinct counts, correlation), prices plans with a cost model like section 2's, and picks the
cheapest. `choose_plan` is that loop in miniature: within 3.7% of the measured-cheapest plan over
60 random selectivities (`query_check.cpp`).

**Most bad plans are bad estimates:** stale statistics after a bulk load, correlated columns
treated as independent, parameters unknown at plan time. "Independent" means that the planner
multiplies the selectivities of two conditions, $s_a \cdot s_b$. Example: 1% of the customers live in
some town and 1% have its postcode. The product says 0.01%, but they are the same customers, so the
truth is 1%: a 100× error. The negative control shows the price of a wrong choice: always using the
index at 20% selectivity is **79× slower** than the scan (cost 15,857 vs 200). In production compare
*estimated* and *actual* rows at every node of `EXPLAIN (ANALYZE, BUFFERS)`; a 10× mismatch is your
bug.

| Join | How | Work (2,000 × 500 rows, `query_plan.cpp`) | Use when |
|---|---|---|---|
| Nested loop | each left row scans the right side | $\lvert L \rvert \cdot \lvert R \rvert$ = 1,000,000 | one side is tiny |
| Index nested loop | each left row seeks a B-tree on the right | $\lvert L \rvert \cdot h$ pages = 4,000 (height $h$ = 2) | OLTP: small outer side, index on the join key |
| Hash join | build a hash table on the smaller side, probe | $\lvert L \rvert + \lvert R \rvert$ = 2,500 (memory: build side) | large unsorted inputs, equality joins |
| Sort-merge | sort both, merge | about $n \log_2 n$ = 2,000 × 11 = 22,000 comparisons (measured with both sorts and the merge: 22,107) | inputs already sorted, range joins |

![Join cost](images/join_cost.svg)

**What to look at:** on log-log axes a power becomes a slope, because $\log n^2 = 2 \log n$: ten
times more rows move the nested loop up by two factors of ten (slope 2), hash and index nested loop
by one (slope 1). At $n = 10{,}000$ that is $10^8$ comparisons against 20,000, a 5,000× gap;
sort-merge needs about ten times the work of a hash join. Hash and index nested loop overlap because
at this size the B-tree has height 2, i.e. 2 page reads per row, the same as the hash join's 2
operations per row.

## 4. Transactions and ACID, precisely

**The problem.** A transfer debits one account and credits another. A crash between the writes
loses money; two interleaved transfers can create it. The four letters (Härder & Reuter, 1983)
are four different guarantees:

| Letter | Guarantee | Mechanism | Not to be confused with |
|---|---|---|---|
| **A**tomicity | all of a transaction's writes or none, on abort or crash | undo + WAL (`MVCCStore::roll_back`, `TwoPLStore::abort`) | concurrency |
| **C**onsistency | the application's invariants hold before and after | *your* logic, helped by `UNIQUE`, `CHECK`, foreign keys, exclusion constraints | the C of CAP (linearizability, [`../consensus/`](../consensus/)) |
| **I**solation | concurrent transactions behave like *some* serial order (ideally) | locks, MVCC, SSI (sections 7–9) | the default: almost every database runs weaker |
| **D**urability | committed data survives a crash | WAL fsync before the commit is acknowledged, group commit, replicas | surviving disk loss (needs replication) |

**How A and D survive a crash.** The buffer pool may write pages holding uncommitted changes
and does not write a transaction's pages at commit (STEAL/NO-FORCE), so after a crash the disk can
hold changes that must be undone and lack changes that must be redone. ARIES-style recovery
(analysis, redo from the oldest dirty page, undo with compensation log records) handles both;
PostgreSQL skips undo because an aborted transaction's row versions are simply invisible, which is
one reason it needs `VACUUM` (section 8). Both are built and crash-tested in
[`../storage_engines/`](../storage_engines/) section 13.

**C is the odd one out**: a property of your data that A, I and D make possible. "At least one
doctor on call" or "no overlapping bookings" span rows, so they hold only if isolation stops
concurrent transactions from jointly breaking them: the rest of this module is about I.
**Durability costs an fsync** per commit (tens of microseconds on datacenter SSDs with power-loss
protection, milliseconds on network or consumer disks); group commit shares one fsync among
concurrent commits, and PostgreSQL's `synchronous_commit = off` trades the last fraction of a
second of acknowledged commits for latency.

**Serializability** means the result equals running the committed transactions one at a time in
*some* order. `find_serial_order` checks exactly that by brute force: it tries every order. Three
transactions have 3! = 6 orders and four have 24, but ten already have 3.6 million, which is why the
random histories below stay at 3 or 4. `transactions_check.cpp` validates the oracle (40 serial
schedules on each of 5 engines, 200 runs, all accepted with zero aborts; a lost update rejected).
Serializability says nothing about real time: *strict* serializability adds "if T1 commits before
T2 starts, T1 comes first", which is Spanner's external consistency.

## 5. The anomalies, one interleaving at a time

**The problem.** Weaker levels exist because serializability costs waiting or aborts (section
10); each level is defined by the anomalies it lets through (Berenson et al. 1995; Adya 1999 gives
the formal G0/G1/G2 forms). Notation: `r1[x]=0` T1 reads 0, `w2[y]` T2 writes y, `c1` commit,
`a1` abort.

| Anomaly | Interleaving (`anomalies.hpp`) | What goes wrong |
|---|---|---|
| **Dirty write** (P0) | `w1[x=1] w2[x=2] w2[y=2] c2 w1[y=1] c1` | final x=2, y=1: a mix no serial order produces |
| **Dirty read** (P1) | `w1[x=100] r2[x]=100 c2 a1` | T2 used a value that never existed |
| **Non-repeatable read** (P2) | `r1[x]=0 w2[x=1] c2 r1[x]=1` | same query, two answers |
| **Phantom** (P3) | `scan1[b,c)={b1} w2[b5] c2 scan1[b,c)={b1,b5}` | a predicate read changes |
| **Lost update** (P4) | `r1[x]=0 r2[x]=0 w1[x=1] c1 w2[x=1] c2` | two increments, final 1 |
| **Read skew** (A5A) | `r1[x]=50`, T2 moves 10 from x to y and commits, `r1[y]=60` | T1 sees x + y = 110 |
| **Write skew** (A5B) | both read alice=1, bob=1; T1 sets alice=0, T2 sets bob=0; both commit | 0 doctors on call |
| **Phantom write skew** | both scan 09:00–11:00, see none, insert *different* rows | double booking; no row written twice |
| **Read-only anomaly** (Fekete et al. 2004) | withdrawal reads X=0, Y=0; deposit sets Y=20, commits; report reads X=0, Y=20; withdrawal charges a fee, X=−11 | a read-only report observes a state no serial order produces |

Write skew is the one that bites: read an overlapping set, decide, write *disjoint* rows. Every
multi-row "check, then act" has this shape ("seat free?", "balance sufficient across accounts?").

In the code a transaction looks like the application that would send it. `co_await` sends one
statement and pauses the function until the answer is there; during that pause the other
transactions run. This one loses updates when two copies interleave:

```cpp
inline Transaction read_then_add(std::string key, i64 delta) {
    const Value v = co_await read(key);
    co_await write(key, v.number() + delta);
}
```

`anomalies.cpp` runs every interleaving on six engines and asks the oracle; `transactions_check.cpp`
compares the result cell by cell with the documented behaviour:

```
                                                   RU        RC  MySQL RR        SI       SSI       2PL
Dirty write (P0)                                 wait      wait      wait     abort     abort      wait
Dirty read (P1)                               ANOMALY        ok        ok        ok        ok      wait
Non-repeatable read (P2)                      ANOMALY   ANOMALY        ok        ok        ok      wait
Phantom read (P3)                             ANOMALY   ANOMALY        ok        ok        ok      wait
Lost update (P4)                              ANOMALY   ANOMALY   ANOMALY     abort     abort     abort
Lost update, fixed: UPDATE x = x + 1             wait      wait      wait     abort     abort      wait
Read skew (A5A)                               ANOMALY   ANOMALY        ok        ok        ok      wait
Write skew (A5B)                              ANOMALY   ANOMALY   ANOMALY   ANOMALY     abort     abort
Write skew via phantom (double booking)       ANOMALY   ANOMALY   ANOMALY   ANOMALY     abort     abort
Read-only anomaly (Fekete 2004)               ANOMALY   ANOMALY   ANOMALY   ANOMALY     abort      wait
Write skew, fixed: SELECT ... FOR UPDATE         wait      wait      wait     abort     abort      wait
Double booking + FOR UPDATE on the room row      wait      wait      wait   ANOMALY     abort      wait
... + FOR UPDATE and UPDATE the room row         wait      wait      wait     abort     abort      wait
```

![Anomaly matrix](images/anomaly_matrix.svg)

**What to look at:** the red staircase: each level to the right removes a band of anomalies, and
the colour is the *price*: yellow (wait) costs latency, blue (abort) a retry, green (ok) nothing,
because the snapshot never shows the conflicting write. Three rows deserve a second look. "Lost
update" is red under InnoDB REPEATABLE READ: MySQL's default does not detect it. "Write skew"
stays red through snapshot isolation; only SSI and 2PL stop it. "Double booking + FOR UPDATE on the
room row" is red *only* under SI: the lock serializes the two transactions, but the second still
reads from the snapshot it took before waiting (section 10 gives the fix in the last row).

## 6. Isolation levels in real databases: the names lie

| Database | Default | REPEATABLE READ means | SERIALIZABLE means |
|---|---|---|---|
| **PostgreSQL** | READ COMMITTED (snapshot per statement) | **snapshot isolation**: one snapshot per transaction (first statement); updating a row changed since then fails with "could not serialize access due to concurrent update"; no phantoms; write skew allowed | **SSI** since 9.1 (2011); READ UNCOMMITTED behaves as READ COMMITTED |
| **MySQL InnoDB** | REPEATABLE READ | plain `SELECT` reads a snapshot made at the first consistent read; `UPDATE`, `DELETE`, `FOR UPDATE`/`FOR SHARE` act on the *latest* row with next-key (record + gap) locks; no write-conflict check, so lost update and write skew happen | plain `SELECT` becomes `FOR SHARE` when autocommit is off: lock-based |
| **Oracle** | READ COMMITTED | (none) | **snapshot isolation**: allows write skew |
| **SQL Server** | READ COMMITTED with locks (`READ_COMMITTED_SNAPSHOT` makes it statement-snapshot) | locks held to commit, phantoms possible | key-range locking 2PL; separate `SNAPSHOT` level = SI |
| **CockroachDB** | SERIALIZABLE | | serializable MVCC, client retries |
| **Spanner** | | | strict serializability: 2PL + TrueTime timestamps; lock-free snapshot reads |

What the toy models and simplifies: `SNAPSHOT` reproduces PostgreSQL REPEATABLE READ's two rules
(snapshot at the first statement, first-updater-wins; the SI paper's equivalent is
*first-committer-wins*). `MYSQL REPEATABLE READ` reproduces InnoDB's split between consistent
reads and current reads (`current_read`) but **not gap locks**, so its `FOR UPDATE` over an empty
range locks nothing, where InnoDB would block the other insert. `READ UNCOMMITTED` really reads
uncommitted data (as InnoDB and SQL Server do). Independent testing agrees: Jepsen's 2020 analysis
of PostgreSQL 12.3 described REPEATABLE READ as snapshot isolation (allowing G2-item, i.e. write
skew) and found a bug in SSI's conflict detection (involving freshly inserted rows) that let
SERIALIZABLE exhibit G2-item; the patch shipped in the August 2020 minor releases (12.4). Isolation
is code; test invariants, not labels. Names also move: CockroachDB, serializable-only for years,
added READ COMMITTED (preview in 23.2, GA in 24.1) for applications migrated from PostgreSQL, and
Spanner now offers a REPEATABLE READ (snapshot) level next to its default; always ask which level a
given transaction actually runs at.

**The interview answer** to "which anomalies can your design hit?": PostgreSQL defaults to READ
COMMITTED (lost update, write skew possible unless you use atomic updates, `FOR UPDATE`,
constraints or SERIALIZABLE); MySQL defaults to REPEATABLE READ, which still loses updates through
plain reads. **Avoid SERIALIZABLE** for long analytical transactions mixed with hot writes and for
code that cannot retry.

## 7. Two-phase locking: serializability by waiting

**The problem.** The oldest route to serializability is to stop transactions from touching the
same data at once. **Strict 2PL** (Eswaran et al. 1976): S lock before reading, X lock before
writing, release nothing until commit or abort. Acquire-only then release-only ("two phases") means
the order of the transactions' *lock points* is a serial order consistent with every conflict. Why?
The lock point of a transaction is the moment it holds all its locks. Suppose a statement of T1
conflicts with a later statement of T2. Then T1 released that lock before T2 got it. T1 releases
only after its own lock point, and T2 gets locks only up to its lock point, so the lock point of T1
comes before the lock point of T2. Follow such conflicts from one transaction to the next and the
times only grow, so you can never come back to where you started: there is no cycle, and sorting by
lock point gives the serial order.

```cpp
/// COMPATIBLE[held][wanted]: may two transactions hold these locks on one row at the same time?
static constexpr bool COMPATIBLE[2][2] = {{true, false},    // S is held: S yes, X no
                                          {false, false}};  // X is held: S no,  X no
```

`transactions_check.cpp`: 250 random histories under strict 2PL, all serializable (85 of 864
transactions aborted as deadlock victims). Release each S lock right after the read (lock-based
READ COMMITTED) and 91 of the same 250 become non-serializable. **Phantoms need range locks:** a
scan that found nothing locks no row, so InnoDB locks gaps (next-key locks) and SQL Server key
ranges; `LockManager::acquire_range` is the toy, and `range_locks = false` lets the double booking
through.

**Deadlocks.** Two read-modify-writes of one row deadlock on the S→X upgrade
(`./run databases/twopl`):

```mermaid
sequenceDiagram
    participant T1
    participant LM as Lock manager
    participant T2
    T1->>LM: S lock x, read x = 0
    T2->>LM: S lock x, read x = 0 (S is compatible with S)
    T1->>LM: upgrade to X to write x = 1
    LM-->>T1: wait, T2 holds S
    T2->>LM: upgrade to X to write x = 1
    LM-->>T2: wait, T1 holds S
    Note over LM: wait-for graph T1 to T2 to T1 is a cycle
    LM-->>T2: abort, the youngest is the victim
    LM-->>T1: X granted, commit, x = 1
```

| Policy | How | Cost |
|---|---|---|
| Detection (InnoDB, PostgreSQL, SQL Server) | find a cycle in the wait-for graph, abort a victim | graph work; PostgreSQL checks only after `deadlock_timeout` (1 s default) |
| Timeout | abort waits longer than T | slow, aborts healthy waits (`innodb_lock_wait_timeout` defaults to 50 s) |
| Wait-die / wound-wait | timestamps decide who may wait | aborts transactions that would never have deadlocked |
| Ordered locking (app) | lock rows in a global order | needs all keys up front |

Asking for the strongest lock first (`SELECT ... FOR UPDATE`) turns the upgrade deadlock into a
plain wait. `transactions_check.cpp` checks that wait-for cycles of 2 to 6 transactions are broken
by aborting exactly the youngest. **Avoid 2PL** for long readers mixed with writers (a report's S
locks block every writer it touched; section 10) and for locks held across user think time. Its
strength: conflicts that can wait do not abort, and work is rarely thrown away at commit.

## 8. MVCC and snapshot isolation: readers never wait

**The problem.** Under 2PL a report that read 10,000 rows holds 10,000 S locks and blocks every
writer touching them. Multi-version concurrency control removes reader–writer conflicts: a write
appends a new *version*; each reader picks the version its snapshot allows. PostgreSQL, InnoDB,
Oracle, CockroachDB and Spanner are all multi-version.

```mermaid
flowchart LR
    subgraph chain["Version chain of row x"]
        V0["x = 0<br/>creator: init<br/>commit_ts 0"] --> V1["x = 1<br/>creator: T1<br/>commit_ts 3"] --> V2["x = 2<br/>creator: T4<br/>uncommitted"]
    end
    R1["T2, snapshot ts 2"] -.->|"sees"| V0
    R2["T3, snapshot ts 3"] -.->|"sees"| V1
    W["T4 itself"] -.->|"sees its own write"| V2
```

**Visibility** (`MVCCStore::visible`) for a snapshot taken at time $s$: your own uncommitted write if
any, else the version with the largest `commit_ts <= s`; other transactions' uncommitted versions
and anything committed after $s$ are invisible. READ COMMITTED uses $s$ = now at every statement;
snapshot isolation fixes $s$ at the first statement. (PostgreSQL stores `xmin`/`xmax` on each tuple;
InnoDB keeps the newest row in place and rebuilds old versions from undo logs: same idea.)

**First-updater-wins** stops lost updates (`MVCCStore::lock_for_write`):

```cpp
if (first_updater_wins(tx.level)) {
    const Version* newest = newest_committed(key);
    if (newest && *newest->commit_ts > snapshot(tx)) {
        roll_back(tx);
        throw Aborted("could not serialize access due to concurrent update");
    }
}
```

A writer that finds the row committed by someone else after its snapshot aborts; if the other
writer is still running it waits on the row lock first. `transactions_check.cpp` verifies the
snapshot property on 250 random histories: every committed SI transaction read exactly what it
would have read running alone on its snapshot (0 violations), so no dirty, non-repeatable or
skewed reads. **But SI never checks reads**: transactions that read overlapping data and write
disjoint rows both commit, and **67 of the 250 histories (27%) are not serializable** under SI,
despite 216 of 864 transactions aborted by first-updater-wins.

**Vacuum and bloat.** `MVCCStore::vacuum` computes the *horizon* (oldest active snapshot) and keeps,
per row, the newest version at or before it plus everything newer; it never changes what an active
snapshot sees (600 random steps, 89 versions reclaimed with transactions open). The catch: **one old
snapshot pins every version created after it** (`./run databases/mvcc`: 5 updates under an
open snapshot leave 6 versions, vacuum removes 0; after it commits, 5).

![Version bloat](images/version_bloat.svg)

**What to look at:** 8 clients updating 50 rows, vacuum every 25 ticks: green saw-tooths between 50
and ~100 versions. One read-only transaction open from tick 200 to 1,200 (red) makes vacuum
useless: versions climb linearly to 1,313, 13× the normal peak of 102. In PostgreSQL the culprits
are idle `BEGIN`s, long analytics queries, replicas with `hot_standby_feedback = on` and abandoned
replication slots: bloat, slower scans and, in the extreme, the 32-bit transaction-id counter
nearing wraparound, where PostgreSQL forces aggressive vacuuming and finally refuses new
transactions. (32 bits give $2^{32}$, about 4.3 billion ids, and PostgreSQL compares them on a circle:
the 2.1 billion before the current one are "the past", the others "the future". An old row version
that vacuum never froze would one day count as future, and vanish.) Watch `age(backend_xmin)` and set
`idle_in_transaction_session_timeout`.

## 9. Serializable snapshot isolation: SI plus the missing read check

**The problem.** We want SI's non-blocking reads *and* serializability. Fekete et al. (2005) proved
which pattern every non-serializable SI history contains; Cahill, Röhm & Fekete (2008) turned it
into an algorithm that PostgreSQL 9.1 shipped (Ports & Grittner, VLDB 2012).

If T1 reads a version and a *concurrent* T2 writes a newer one T1 did not see, T1 must precede T2
in any equivalent serial order: an **rw-antidependency** T1 →rw→ T2. A history is not serializable
when such "must come before" arrows form a cycle, and the theorem of Fekete et al. (2005) says that
under SI every such cycle contains two consecutive rw-antidependencies:

```mermaid
flowchart LR
    Tin["T_in<br/>read a version the pivot overwrote"] -- "rw" --> P["pivot<br/>incoming AND outgoing rw edge"]
    P -- "rw" --> Tout["T_out<br/>overwrote a version the pivot read"]
    Tout -.->|"any dependency closes the cycle"| Tin
```

SSI records reads (non-blocking SIREAD locks on rows and on scanned ranges), turns read/write
overlaps between concurrent transactions into edges (`note_read`, `note_write`), and aborts a
transaction that would become a pivot: at commit if it has a live incoming *and* outgoing edge,
or immediately if a new edge completes the structure around an already committed pivot
(`rw_edge`, `dangerous`).

Write skew is the smallest example. T1 read Bob's row and T2 overwrote it, so T1 → T2. T2 read
Alice's row and T1 overwrote it, so T2 → T1. The cycle has only these two arrows; T1 and T2 are each
other's T_in and T_out, so both are pivots, and aborting one of them breaks the cycle
(`isolation_visual.cpp` prints `T1 -> T2, T2 -> T1`).

**It works:** 0 of 250 random histories non-serializable (vs 67 under SI). Without range tracking
(`track_ranges = false`) the double booking commits, exactly like 2PL without range locks. **It
costs false positives:** the pattern is necessary, not sufficient. SSI aborted 314 of 864
transactions vs 216 under SI, and in **31 histories SI was already serializable but SSI aborted
more**. Our "SSI-lite" is conservative; PostgreSQL cuts false positives (only abort if T_out
committed first, read-only optimizations, `SERIALIZABLE READ ONLY DEFERRABLE` which waits for a safe
snapshot and then cannot fail) and, under memory pressure, coarsens row locks to page or relation
locks (more false positives, bounded memory).

![Random histories](images/random_histories.svg)

**What to look at:** the trade-off of this module in two bars per engine. READ COMMITTED and InnoDB
REPEATABLE READ almost never abort (1%) and are wrong in about half of the random interleavings
(54% and 49%); lock-based READ COMMITTED 36%; SI 27% while aborting 25%. SSI and strict 2PL are
always right: SSI with 36% aborts on this tiny 4-key workload, 2PL with 10% (deadlock victims)
plus blocking the bar does not show. **Avoid SSI** for long read-heavy transactions next to hot
writers (they keep becoming pivots) and for code that cannot retry; always retry SQLSTATE `40001`
(serialization failure) and `40P01` (deadlock).

## 10. Contention: who waits, who aborts, who lies

**The problem.** Correct engines differ in *how* they pay for conflicts. `contention.hpp`: 8 clients,
$N$ hot rows; half the transactions read 6 rows, half do 2 read-modify-writes. Each committed
update adds exactly 2 to the sum of all rows, so the final sum counts silently lost increments.

![Contention](images/contention.svg)

**What to look at:** at 1,000 rows every engine commits ~1,320 transactions per 1,000 ticks. That is
about the most this workload allows: a report needs 7 ticks (6 reads and a commit) and an update 5
(2 reads, 2 writes, a commit), 6 on average, so 8 clients finish 8 / 6 = 1.33 transactions per tick.
At 20 hot rows: 2PL falls to 700 (24% of attempts aborted, 40% of client time blocked, 449 deadlocks);
SI and SSI keep ~1,050 (21–22% aborted, 5% blocked); READ COMMITTED leads with 1,270 **and silently
loses 15.8% of its increments** (45% at 5 rows). READ COMMITTED with `SELECT ... FOR UPDATE`
(dashed) is correct and fast (1,215): when you know which rows you will write, lock them first.
(The figure uses seed 1. `./run databases/contention` uses seed 0, so its table reads 715 (2PL),
1,046 (SI), 1,266 (READ COMMITTED) and 1,210 (with `FOR UPDATE`) for the same cells: same shape,
numbers within ~2%.)

| Strategy | Fails by | Best when | Example |
|---|---|---|---|
| Pessimistic (2PL, `FOR UPDATE`) | waiting, deadlocks | conflicts likely, retries expensive | seat inventory in a flash sale |
| Optimistic (OCC, SI, SSI, version columns) | aborts | conflicts rare, reads dominate | document edits, profiles |
| One atomic statement | nothing (lock held for microseconds) | the decision fits one statement | counters, stock decrement |
| RC + read-modify-write | silently wrong data | never, for invariants | (the bug) |

**The toolbox for "check, then act"**, cheapest first:

1. **One atomic statement:**
   `UPDATE accounts SET balance = balance - 100 WHERE id = 1 AND balance >= 100`, check the row
   count ("Lost update, fixed" in section 5: never red).
2. **Version column (compare-and-set):** `UPDATE ... SET v = ?, version = version + 1 WHERE id = ?
   AND version = ?`; 0 rows means retry. OCC (Kung & Robinson 1981) by hand; HTTP's `ETag`/
   `If-Match` ([`../api_design/`](../api_design/)).
3. **`SELECT ... FOR UPDATE`:** converts read-write into write-write conflicts. Only for rows that
   exist.
4. **Materialize the conflict:** create rows to lock (one per room per day or slot). Under
   PostgreSQL REPEATABLE READ also *write* that row (`UPDATE rooms SET version = version + 1`),
   otherwise the second transaction's old snapshot misses the first booking (the last two rows of
   section 5).
5. **A constraint:** `UNIQUE (room_id, slot)` or PostgreSQL's `EXCLUDE USING gist (room_id WITH =,
   during WITH &&)` rejects overlaps at every isolation level: declarative and immune to forgotten
   locks.
6. **SERIALIZABLE + retry loop:** covers even the invariants nobody wrote down, at the cost of
   aborts.

Do not hold locks across network calls or user think time; for a single scorching row (a global
counter) shard it into N rows and sum on read, or queue the increments
([`../messaging/`](../messaging/)).

## 11. Connection pooling: why 5,000 connections is a bug

**The problem.** PostgreSQL forks a process per connection with its own memory (megabytes, plus
`work_mem` per sort/hash node) and per-connection bookkeeping; the default `max_connections` is
100. 50 application servers × 100 threads want 5,000. But the connections *busy* at any moment are
the transactions that arrive per second × the seconds that each one holds a connection:
2,000 × 0.005 = **10**, however many clients exist. This is **Little's law**, usually written
$L = \lambda W$ with $\lambda$ (lambda) for the arrival rate and $W$ for the holding time
([`../estimation/`](../estimation/) section 5 derives it).

How many more than 10 do we need? Arrivals come in bursts, so sometimes all $c$ connections are busy
and a transaction must wait. **Erlang C** is the probability of that, for random (Poisson) arrivals
and exponentially distributed transaction times, a so-called M/M/c queue. Write $a$ for the average
number of busy connections, the 10 from above:

```math
P(\text{wait}) = \frac{T}{1 + a + \frac{a^2}{2!} + \dots + \frac{a^{c-1}}{(c-1)!} + T},
\qquad T = \frac{a^c}{c!} \cdot \frac{c}{c - a}
```

For $a = 10$ and $c = 11$ this gives 0.682. `erlang_c` in `pooling.hpp` computes it, and
[`../estimation/`](../estimation/) section 7 derives it. `simulate_pool` plays the same queue
transaction by transaction (Little's law within 1.0%, P(wait) within 0.013 of Erlang C in
`query_check.cpp`). In the table, "p99 wait" is the wait that 99% of the transactions stay at or
below:

| pool | utilization | P(wait) sim / Erlang C | mean wait | p99 wait |
|---|---|---|---|---|
| 11 | 90.2% | 0.666 / 0.682 | 3.10 ms | 18.73 ms |
| 12 | 82.7% | 0.440 / 0.449 | 1.03 ms | 9.05 ms |
| 14 | 70.9% | 0.164 / 0.174 | 0.20 ms | 3.48 ms |
| 16 | 62.0% | 0.052 / 0.057 | 0.05 ms | 1.50 ms |
| 20 | 49.6% | 0.004 / 0.004 | 0.002 ms | 0 |

![Pool sizing](images/pool_sizing.svg)

**What to look at:** p99 wait drops from about 20 ms at 11 connections to 0 at 19; 20 → 50 buys
nothing. The 0 is exact, not rounded: with 19 connections only 0.8% of the transactions wait at all,
so the 99th of every 100 does not. The simulated P(wait) sits on the Erlang C curve. So 5,000
application threads need **19** server connections for P(wait) < 1%, not 5,000.

**PgBouncer** (or RDS Proxy, pgcat) multiplexes clients onto a small server pool: *session* mode
(one server connection per client), *transaction* mode (lent per transaction: the 5,000 → 19
above), *statement* mode. Transaction mode breaks session state: `SET`, session advisory locks,
`LISTEN`/`NOTIFY`, temp tables, and, before PgBouncer 1.21 (2023, `max_prepared_statements`),
protocol-level prepared statements; give such workloads a small separate session pool. A widely quoted starting point for
the database-side pool (HikariCP's pool-sizing notes) is `2 × cores + effective spindles`: a few
dozen, far below the thousands people configure.

## 12. Scaling a relational database, and choosing one

**The problem.** One primary takes every write. The usual path, cheapest and most reversible first:

1. **Fix queries:** indexes, N+1s, keyset pagination (`WHERE id > ? ORDER BY id LIMIT 100`, not
   `OFFSET`), long transactions. Often 10× for free.
2. **Scale up:** hundreds of vCPUs, terabytes of RAM; a working set in memory turns disk reads
   into memory reads. Cheap in engineering time, but a cliff at the largest instance.
3. **Cache and read replicas** ([`../caching/`](../caching/), [`../replication/`](../replication/)):
   async replicas lag, so route read-your-writes to the primary or wait for the replica to pass
   the write's LSN. Replicas do not help writes.
4. **Vertical partitioning:** move table groups that are not joined to their own databases
   (Figma's first step).
5. **Sharding** ([`../partitioning/`](../partitioning/)): choose the key so a transaction touches
   one shard (tenant, workspace, user); cross-shard joins become application work (Instagram,
   Notion).
6. **Distributed SQL:** Spanner (TrueTime, Paxos), CockroachDB (Raft, serializable by default),
   TiDB (Raft + Percolator-style transactions) put sharding, replication and distributed
   transactions inside the database, at the price of consensus latency per commit
   ([`../consensus/`](../consensus/)). Amazon Aurora keeps one writer but makes storage a
   replicated log service (six copies in three availability zones, 4-of-6 write and 3-of-6 read
   quorums), so replicas and failover are cheap. *HTAP* systems add a column copy fed from the same
   log so analytics run on seconds-old data without an ETL pipeline (TiDB's TiFlash learner
   replicas, in-memory column stores next to the rows): [`../storage_engines/`](../storage_engines/)
   section 11.

**Distributed transactions preview.** Two-phase commit: a coordinator asks every shard to
*prepare* (persist and promise), then to commit. Atomic, but blocked if the coordinator dies
between phases, which is why Spanner and CockroachDB run participants on consensus groups. Across
services prefer sagas ([`../architecture/`](../architecture/)); details in
[`../consensus/`](../consensus/).

**Dual writes and the transactional outbox.** "Update the row, then publish an event / update the
cache / index the search engine" is a distributed transaction in disguise: a crash between the two
calls, or two writers interleaving them in different orders, leaves the copies permanently
different, and no isolation level can help because the second system is outside the transaction.
Write the event into an `outbox` table *in the same transaction* as the business row, and let a
relay or change-data-capture reader of the WAL/binlog (Debezium-style) publish it at least once;
consumers deduplicate by event id. The database log is then the single source of order for every
derived store ([`../messaging/`](../messaging/), cache invalidation in
[`../caching/`](../caching/) section 8).

**Backups are part of the design.** Replicas copy mistakes instantly (`DELETE` without `WHERE`
replicates in milliseconds), so durability against operator error needs base backups plus
archived WAL for point-in-time recovery: RPO = the WAL archiving lag (seconds), RTO = restore time
of the base backup plus WAL replay (hours for multi-TB databases, which is itself a reason to
shard). A backup you have not restored recently is a hypothesis; drill it.

```mermaid
flowchart TD
    Q1{"Multi-row ACID, joins<br/>or ad-hoc queries?"}
    Q1 -- "yes" --> Q2{"One primary lasts 2-3 years?<br/>roughly 10k writes/s, a few TB"}
    Q2 -- "yes" --> PG["PostgreSQL or MySQL<br/>+ replicas + cache"]
    Q2 -- "no" --> Q3{"Shard key keeps each<br/>transaction on one shard?"}
    Q3 -- "yes" --> SH["Sharded PostgreSQL or MySQL<br/>Vitess, Citus, app-level"]
    Q3 -- "no" --> NS["Distributed SQL<br/>Spanner, CockroachDB, TiDB"]
    Q1 -- "no" --> Q4{"Always by key, huge scale,<br/>predictable latency?"}
    Q4 -- "yes" --> KV["DynamoDB, Cassandra, Bigtable"]
    Q4 -- "no" --> Q5{"Main query shape?"}
    Q5 -- "full-text" --> ES["Elasticsearch, OpenSearch"]
    Q5 -- "time ranges" --> TS["Time-series DB"]
    Q5 -- "multi-hop" --> GR["Graph DB"]
    Q5 -- "big scans" --> OL["Column store / warehouse"]
```

The thresholds are conversation starters, not limits: a tuned primary on large hardware goes well
beyond them, and a badly indexed one falls over far below.

## 13. Case studies

### PostgreSQL: shipping serializable snapshot isolation

- **Context:** Before 9.1 (2011), PostgreSQL's `SERIALIZABLE` was snapshot isolation (as Oracle's
  still is): write skew allowed under the strongest name.
- **Problem:** Users needed true serializability, but strict 2PL would bring back reader–writer
  blocking to an MVCC database whose users relied on readers never waiting.
- **What they did:** Implemented Cahill et al.'s SSI (section 9; `rw_edge`/`dangerous` are the
  toy): non-blocking SIREAD locks on rows, pages or relations, rw-antidependency tracking, aborts
  of would-be pivots; plus read-only optimizations (`READ ONLY DEFERRABLE`) and bounded memory by
  summarizing old transactions and coarsening locks.
- **Trade-off / what it cost:** False-positive aborts (31 of our 250 histories), bookkeeping, and
  every application must retry SQLSTATE `40001`.
- **Lesson for your interviews:** "SERIALIZABLE need not mean locking: SSI keeps reads
  non-blocking and aborts only dangerous rw-structures; I keep transactions short and retryable."
- **Source:** Ports & Grittner, *Serializable Snapshot Isolation in PostgreSQL*, VLDB 2012;
  Cahill, Röhm & Fekete, *Serializable Isolation for Snapshot Databases*, SIGMOD 2008.

### Flexcoin and Poloniex (2014): races that emptied the vault (postmortem)

- **Context:** Two Bitcoin exchanges in March 2014, web applications storing balances in a database.
- **Problem:** Transfer/withdrawal code read the balance, checked it, then wrote the new balance,
  without isolation preventing concurrent requests from all passing the check. Attackers sent many
  simultaneous requests. Flexcoin reported losing 896 BTC and shut down; Poloniex reported losing
  about 12% of its bitcoin holdings as balances went negative.
- **What they did:** Flexcoin closed. The fix is any tool of section 10: an atomic conditional
  `UPDATE` with a row-count check, `FOR UPDATE`, `CHECK (balance >= 0)`, or SERIALIZABLE with
  retries. It is section 5's "Lost update" row and the RC line of the contention figure (15.8% of
  increments lost at 20 hot rows).
- **Trade-off / what it cost:** The fix costs a row lock for one statement; the bug cost the business.
- **Lesson for your interviews:** "A read-check-write on money under READ COMMITTED is a race an
  attacker can drive with parallel requests; I make it one atomic statement and add a constraint."
  The ACIDRain paper found the same bug class in popular open-source e-commerce applications
  running at default isolation levels.
- **Source:** Warszawski & Bailis, *ACIDRain: Concurrency-Related Attacks on Database-Backed Web
  Applications*, SIGMOD 2017 (discusses both incidents).

### Uber: from PostgreSQL to MySQL (2016)

- **Context:** Uber's early back end ran on PostgreSQL; they were building Schemaless, a sharded
  layer, on MySQL.
- **Problem:** At their write rates: each update creates a tuple at a new address, so every
  secondary index gets a new entry unless the update is HOT (section 2); physical WAL replication
  was bandwidth-heavy across data centres; MVCC on replicas forced a choice between cancelling long
  replica queries and bloating the primary; major upgrades were hard; process-per-connection was
  expensive (section 11).
- **What they did:** Moved to InnoDB, whose secondary indexes reference the primary key (updates
  to non-indexed columns leave them alone) and whose logical replication works across versions.
- **Trade-off / what it cost:** InnoDB has its own costs (two B-tree lookups per secondary-index
  read, undo purge lag); the PostgreSQL community published detailed responses, and later releases
  addressed some points (logical replication in PostgreSQL 10). A multi-year migration.
- **Lesson for your interviews:** "MVCC and index design set write amplification; for an
  update-heavy, index-heavy table I check HOT-update rates or prefer primary-key-referencing
  secondary indexes."
- **Source:** Evan Klitzke, *Why Uber Engineering Switched from Postgres to MySQL*, Uber
  Engineering blog, 2016.

### Instagram: logical shards and IDs that encode the shard (2011)

- **Context:** A small team on PostgreSQL with fast-growing photo and like tables.
- **Problem:** Data outgrew one primary; IDs had to be unique and time-sortable without a central
  ticket server.
- **What they did:** Several thousand *logical* shards (PostgreSQL schemas) on far fewer physical
  servers, so rebalancing moves whole shards. 64-bit IDs: 41 bits of milliseconds since a custom
  epoch, 13 bits of shard id, 10 bits of per-shard sequence, generated in PL/pgSQL.
- **Trade-off / what it cost:** Cross-shard queries moved to the application; the logical shard
  count was fixed up front.
- **Lesson for your interviews:** "Many more logical shards than machines, and the shard id inside
  the primary key so routing needs no lookup" ([`../partitioning/`](../partitioning/),
  [`../interviews/04-unique-id-generator.md`](../interviews/04-unique-id-generator.md)).
- **Source:** *Sharding & IDs at Instagram*, Instagram Engineering blog, September 2011 (the copy on
  Medium is dated 2012).

### Notion: sharding a PostgreSQL monolith by workspace (2021)

- **Context:** Every Notion block lived in one PostgreSQL database growing very fast.
- **Problem:** Shrinking CPU/I-O headroom and, per their post, VACUUM falling behind with
  transaction-id wraparound looming (section 8): existential for a single primary.
- **What they did:** Application-level sharding: 480 logical shards on 32 physical databases,
  keyed by workspace id so transactions stay in one shard; migration by double-writes, backfill,
  verification, then cut-over.
- **Trade-off / what it cost:** Harder cross-workspace queries; routing and migration tooling built
  in-house. A later post describes re-sharding onto more machines, made easier by logical shards.
- **Lesson for your interviews:** "Shard by the tenant boundary transactions already respect, use
  many logical shards, and migrate with double-writes plus verification."
- **Source:** Garrett Fidalgo, *Herding elephants: Lessons learned from sharding Postgres at
  Notion*, Notion blog, 2021.

### Figma: vertical partitioning first, horizontal sharding second (2023, 2024)

- **Context:** Figma ran on one large Amazon RDS PostgreSQL instance; their 2024 post says the
  database stack grew almost 100× since 2020.
- **Problem:** Approaching the biggest instance and single-primary limits.
- **What they did:** First, *vertical partitioning*: groups of related tables moved to their own
  databases (section 12, step 4). Then *horizontal sharding* on RDS PostgreSQL: tables sharing a
  shard key grouped into "colos", a query-routing proxy (DBProxy) that parses SQL, and *logical*
  sharding (per-shard views) to validate the application before moving data physically.
- **Trade-off / what it cost:** Limits on cross-shard joins and transactions, a new critical
  service, and a long incremental program instead of a riskier move to a new database.
- **Lesson for your interviews:** "Do the cheap moves in order (tune, scale up, split table
  groups, shard), and make the application shard-aware before the data moves."
- **Source:** *The growing pains of database architecture* (Figma blog, 2023); *How Figma's
  databases team lived to tell the scale* (Figma blog, 2024).

### GitHub: online schema changes without triggers (gh-ost, 2016)

- **Context:** Large MySQL clusters with busy tables that must stay online during `ALTER TABLE`.
- **Problem:** Trigger-based tools (pt-online-schema-change and similar) copy writes to a "ghost"
  table synchronously inside each transaction; on busy tables the triggers added load and lock
  contention and could not be paused cleanly.
- **What they did:** gh-ost copies rows in chunks and applies ongoing changes by tailing the
  row-based binary log asynchronously; it throttles on replica lag, pauses, can be tested on a
  replica, and controls the final cut-over.
- **Trade-off / what it cost:** Needs row-based binlogs and another moving part; the ghost table
  trails until cut-over.
- **Lesson for your interviews:** "Schema changes are production operations: online tools
  (gh-ost, pg_repack) or expand/contract migrations, never a locking `ALTER` on a hot table."
- **Source:** Shlomi Noach, *gh-ost: GitHub's online schema migration tool for MySQL*, GitHub
  blog, 2016.

## 14. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing a database | picks PostgreSQL or DynamoDB with reasons | maps each access pattern to a store, sizes it for 3 years, names the shard key | knows which choices are reversible, budgets the eventual migration, minimizes the number of stores |
| Concurrency correctness | uses transactions | names the anomalies of the actual level and fixes them (atomic updates, locks, constraints) | sets org policy: default level, mandatory retry wrapper, constraints for invariants, concurrency tests |
| Indexes and queries | adds an index when slow | designs composite/covering/partial indexes from query shapes, reads `EXPLAIN ANALYZE` | treats indexes as a write/memory budget; owns slow-query and unused-index dashboards; catches plan regressions in CI |
| Scaling | adds replicas and a cache | plans scale-up → split → shard with lead times | makes APIs shard-aware years ahead; tenant shards double as blast-radius cells |
| Operability | has backups | monitors lag, bloat, long transactions, connections | drills restores and failovers, makes online DDL routine |

- **The question behind "which database?"** is "what are your invariants and access patterns, and
  what happens when you outgrow it?" Answer in that order.
- **Isolation is an org decision.** A large codebase at READ COMMITTED *will* contain lost updates;
  moving to SERIALIZABLE later needs every transaction to be retry-safe. Choose "SERIALIZABLE (or
  explicit locking) + retry wrapper + idempotency" on day one; if you inherit RC, fix money and
  inventory paths with constraints and atomic statements first.
- **Scale-up math beats premature sharding.** Assume a large primary plus two replicas costs on the
  order of \$20k–\$40k/month, and sharding costs 4 engineers × 12 months at a fully loaded \$300k
  per engineer-year: \$1.2M plus permanent complexity, i.e. 30–60 months of bigger hardware. Shard
  when the growth trend says the largest box will not outlast the sharding project's lead time.
- **Indexes have second-order effects:** write latency, WAL and replication volume, buffer-pool
  pressure, vacuum work, and lost HOT updates on PostgreSQL.
- **Long transactions are a reliability risk:** one forgotten snapshot caused 13× bloat in section
  8; set statement, lock and idle-in-transaction timeouts as platform defaults.
- **Shard keys are blast-radius boundaries:** sharding by tenant (Notion, Instagram's logical
  shards) makes the shard the unit of migration, restore and incident containment.

## 15. Practical tips, debugging and common interview mistakes

**Debugging.** *p99 doubled, CPU fine:* lock waits (`pg_stat_activity.wait_event_type = 'Lock'`,
`pg_blocking_pids`, MySQL `performance_schema.data_lock_waits`); one long transaction on a hot row
serializes everyone (2PL spent 40% of client time blocked at 20 hot rows). *Slower every day:*
bloat (`n_dead_tup`, oldest `backend_xmin`, idle-in-transaction sessions, replication slots).
*Fast yesterday:* a plan change; compare estimated vs actual rows, run `ANALYZE`. *Deadlocks after a
deploy:* two paths lock rows in different orders, or a new read-then-update (S→X upgrade); fix
the order or `FOR UPDATE` first. *Serialization failures spiked:* a long SERIALIZABLE transaction
became a pivot; shorten it or use `READ ONLY DEFERRABLE`, and back off retries with jitter
([`../reliability/`](../reliability/)). *Too many connections:* pool, do not raise
`max_connections`.

**Tips.** No network calls inside transactions. Retry wrapper + idempotent bodies
([`../api_design/`](../api_design/)). Invariants in the schema (`UNIQUE`, `CHECK`, foreign keys,
exclusion constraints). Keyset pagination. Online DDL: nullable column, batched backfill,
`NOT VALID` then `VALIDATE`, `CREATE INDEX CONCURRENTLY`. Test concurrency by replaying
interleavings like `anomalies.hpp` with two sessions; single-threaded tests never find these bugs.

**Interview mistakes.** Saying "ACID" without naming the isolation level, or assuming the default
is serializable. Treating PostgreSQL and MySQL REPEATABLE READ as equal. "Read availability, then
insert" booking flows. An index per query with no write cost. Sharding or NoSQL before quantifying
QPS, size and growth. 2PC across services as the default.

## 16. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What does each letter of ACID guarantee, and why is "C" the odd one out?
   <details><summary>Answer</summary>

   A: all writes of a transaction or none (undo + WAL). C: application invariants hold before and after; the engine only helps through constraints. I: concurrent transactions do not see each other's intermediate states, ideally equivalent to some serial order. D: committed data survives a crash (fsync the WAL before acknowledging). C is a property of your data that A, I and D make possible, not an engine guarantee; it is unrelated to the C of CAP.

   **Follow-up:** Transfers commit on a primary that replicates asynchronously; which guarantee can still fail after the commit, and how? — Durability across failover: an acknowledged commit that had not reached the replica is lost if the primary dies and the replica is promoted. ACID's D is per node; synchronous or quorum replication extends it at the cost of a round trip per commit ([`../replication/`](../replication/)).

   </details>

2. [Senior] The database crashes in the middle of a transaction that has written 10,000 rows. What
   happens on restart, and why is a commit only one log flush?
   <details><summary>Answer</summary>

   A commit appends a COMMIT record and flushes the WAL (shared by group commit); data pages are written later (NO-FORCE), and pages with uncommitted changes may already be on disk (STEAL). On restart, redo replays the log from the checkpoint so committed changes that never reached their pages come back; the interrupted transaction's changes are undone with logged compensation records (ARIES, InnoDB's undo logs) or, in PostgreSQL, simply stay invisible because the transaction never committed, until `VACUUM` removes them. [`../storage_engines/`](../storage_engines/) section 13 builds this and survives 1,500 random crashes.

   **Follow-up:** Why not write the 10,000 rows' pages at commit and skip the log? — That is FORCE: one random write per page on the commit path instead of one sequential append, no atomicity if the crash lands halfway through the page writes (unless pages are shadowed), and the buffer pool would have to hold every page of a large transaction until commit.

   </details>

3. [Senior] When do you choose a document, wide-column or relational database? One example each.
   <details><summary>Answer</summary>

   Relational for multi-row transactions, joins, ad-hoc queries (payments, inventory). Document for whole-aggregate access with an evolving shape (catalog, profile). Wide-column for huge write rates with range scans inside a partition (messages per channel, readings per device), modelled backwards from each query. Default to relational unless you can name the query or scale it cannot serve.

   **Follow-up:** Six months in, product wants 'all orders containing product X' from a DynamoDB table keyed by customer; options? — A global secondary index on product (eventually consistent, extra write cost, a hot partition for best-sellers), a second table fed from the change stream, or an export to analytics; or admit that a relational database would have served it with one index.

   </details>

4. [Senior] Estimate the page reads for a primary-key lookup in a 1-billion-row table.
   <details><summary>Answer</summary>

   Fan-out 200–500 gives about 4 levels (`btree_height(1'000'000'000) == 4` at $F = 200$). The top two levels are cached, so 1–2 disk reads, plus one heap page if the index is not clustered or covering: well under a millisecond on SSD.

   **Follow-up:** The index is on a random UUID and the table is 10× RAM; how many reads per lookup now? — The internal levels are still small enough to cache, but the leaves are not, so expect ~1 random leaf read plus the heap page: ~2 I/Os. Inserts suffer more: each lands on a random leaf that must be read and later written back.

   </details>

5. [Senior] With an index on `(a, b)`, which can seek: `a = 1`, `b = 2`, `a = 1 AND b > 5`, `a > 1
   AND b = 2`?
   <details><summary>Answer</summary>

   `a = 1` yes; `b = 2` no (not a leftmost prefix); `a = 1 AND b > 5` yes, tightly; `a > 1 AND b = 2` seeks on `a > 1` only and filters `b` entry by entry. Equality columns first, then one range column: 4 entries examined vs 30,000 with the reversed index in section 2.

   **Follow-up:** The query is `a IN (1, 2, 3) AND b > 5 ORDER BY b LIMIT 10`; does `(a, b)` still deliver rows in order? — It seeks three ranges, each sorted by `b`, but the combined output is not; the engine must merge or sort the three runs (a top-N sort is cheap when each run is short). If many rows qualify, an index leading on `b` that filters `a` may win; check the plan.

   </details>

6. [Staff] Why might the database ignore your index? Derive the crossover.
   <details><summary>Answer</summary>

   Each match of an uncorrelated index costs a random page (4), the scan costs 1 per page, so the index wins only while $4m < P$: 250 rows (0.25%) of a 1,000-page table; measured 49 vs formula 50 on 200 pages. Correlated columns and bitmap scans move the crossover up; stale statistics cause wrong choices (79× slower at 20% selectivity).

   **Follow-up:** The planner picked a sequential scan for a 0.1% query and it is slow; what do you check? — Stale statistics (`ANALYZE`), the column's correlation, `random_page_cost` still at the spinning-disk default of 4 on SSDs, a generic plan for a prepared statement, or an index the predicate cannot use (a function, a cast, another collation).

   </details>

7. [Senior] What is a covering index, and what is the PostgreSQL caveat for index-only scans?
   <details><summary>Answer</summary>

   An index holding every column the query needs (`INCLUDE`), so the heap is skipped: cost 12 vs 68 in `query_plan.cpp`. PostgreSQL keeps visibility in the heap, so index-only scans check the visibility map and still fetch pages not marked all-visible: they shine on well-vacuumed tables.

   **Follow-up:** On a busy table, index-only scans still read the heap; why, and what do you change? — Frequent updates keep pages from being marked all-visible until vacuum runs, so the visibility check falls back to the heap. Vacuum that table more aggressively (per-table autovacuum settings) or accept the heap reads.

   </details>

8. [Senior] What does an index cost on the write path?
   <details><summary>Answer</summary>

   One more B-tree descent, dirty leaf (sometimes a split) and WAL record per insert or indexed-column update, replicated too: six secondary indexes ≈ 7 page modifications per insert. In PostgreSQL a non-HOT update adds entries to all indexes, and indexing a hot column can disable HOT.

   **Follow-up:** Which index do you drop first on a write-heavy table, and how safely? — One never used (`idx_scan = 0` over a full business cycle), then duplicates covered by another index's prefix, then indexes on frequently updated columns that block HOT. Make it invisible first where supported (MySQL 8) or keep the DDL to recreate it ready.

   </details>

9. [Senior] Compare nested-loop, hash and sort-merge joins.
   <details><summary>Answer</summary>

   Nested loop: $\lvert L \rvert \cdot \lvert R \rvert$ comparisons, no memory; with an index on the inner side it is the OLTP default ($\lvert L \rvert \cdot h$ pages). Hash: $\lvert L \rvert + \lvert R \rvert$ work, memory for the smaller side, equality only. Sort-merge: $O(n \log n)$, ideal when inputs arrive sorted and for range joins. At 10,000 × 10,000: $10^8$ vs 20,000 operations.

   **Follow-up:** A hash join spills to disk and runs for minutes; options? — Give that query more memory (`work_mem`), shrink the build side (filter earlier, select fewer columns), fix the estimate that picked the wrong build side, or switch to an index nested loop if the outer side is small.

   </details>

10. [Senior] Define dirty read, non-repeatable read, phantom, lost update, read skew and write skew.
    <details><summary>Answer</summary>

    Dirty read: reading uncommitted data that is later rolled back. Non-repeatable read: the same row read twice gives two values. Phantom: a predicate query returns new rows. Lost update: two read-modify-writes, one overwrites the other. Read skew: reading parts of the data before and after another transaction's commit (x + y = 110). Write skew: both read an overlapping set, write disjoint rows, the invariant breaks (0 doctors on call).

    **Follow-up:** Give a snapshot-isolation history in which only a *read-only* transaction observes an anomaly, and explain why SSI catches it. — Fekete et al. (2004), the `read_only` row of section 5: checking X = 0, savings Y = 0. The withdrawal T2 reads X = 0, Y = 0; the deposit T1 sets Y = 20 and commits; the report T3 reads X = 0, Y = 20 and commits; T2 then charges an overdraft fee (X = −11) because its snapshot had Y = 0. Without T3 the history is serializable (T2 before T1); T3 saw T1 but not T2, so it demands T1 → T3 → T2 while T2 must precede T1: a cycle. SSI sees two consecutive rw-antidependencies, T3 → T2 (T3 read X, T2 overwrote it) and T2 → T1 (T2 read Y, T1 overwrote it), so T2 is a pivot and is aborted at commit (`anomalies.cpp` aborts exactly T2). The lesson: SI anomalies are not only about writers' invariants; a report can publish a state no serial order produces.

    </details>

11. [Staff] What does PostgreSQL's REPEATABLE READ give you, and how does MySQL's differ?
    <details><summary>Answer</summary>

    PostgreSQL: snapshot isolation; one snapshot per transaction, no dirty/non-repeatable/phantom reads, and updating a row changed since the snapshot aborts (no lost updates); write skew is allowed. InnoDB: plain `SELECT`s read a snapshot, but `UPDATE`/`DELETE`/locking reads act on the latest row with next-key locks and no conflict check, so a read-then-write lost update succeeds silently and write skew is allowed.

    **Follow-up:** You move an application from MySQL to PostgreSQL, both at REPEATABLE READ; what new failure must the code handle? — Serialization failures (SQLSTATE `40001`, 'could not serialize access due to concurrent update'), which InnoDB never raised for the same code. Every transaction needs a retry loop around an idempotent body.

    </details>

12. [Staff] Explain MVCC visibility and first-updater-wins.
    <details><summary>Answer</summary>

    Writes append versions stamped with creator and commit timestamp. A transaction with snapshot $s$ sees its own writes, else the newest version with `commit_ts <= s`. Readers never block. A writer takes a row lock and aborts if the row has a version committed after its snapshot (waiting first if the other writer is in flight). That prevents lost updates; reads are never checked, so write skew remains.

    **Follow-up:** Where do the old versions live, and what does a long-running reader cost in PostgreSQL vs InnoDB? — PostgreSQL keeps them in the heap as dead tuples, so a long reader causes bloat until vacuum can clean; InnoDB keeps them in undo logs, so the history list grows, purge lags and reads of old versions walk longer undo chains.

    </details>

13. [Staff] Give the doctors-on-call write skew and three fixes.
    <details><summary>Answer</summary>

    Both on-call doctors check "2 on call" and remove themselves under SI: 0 on call. Fixes: `SELECT ... FOR UPDATE` both rows; SERIALIZABLE (SSI or 2PL) with retries; materialize the invariant in one row both must update (an `on_call_count` with `CHECK (count >= 1)`).

    **Follow-up:** Which fix for an on-call API at 200 requests per second, and why? — Lock or update the group's row (or the materialized count) in the same transaction: deterministic, no retries, a microsecond lock. SERIALIZABLE also works but needs retry handling everywhere and adds false-positive aborts.

    </details>

14. [Staff] How does SSI detect anomalies, and why does it have false positives?
    <details><summary>Answer</summary>

    It records reads (SIREAD locks on rows and ranges) and adds an edge T1 → T2 when a concurrent T2 overwrites what T1 read. Every non-serializable SI history has a pivot with incoming and outgoing rw edges, so SSI aborts would-be pivots. The pattern is necessary but not sufficient: 31 of 250 random histories were aborted although SI's result was already serializable; coarse lock granularity adds more.

    **Follow-up:** After a feature launch, serialization failures jump from 1% to 15%; what do you look at? — New long or range-reading transactions that create rw edges, SIREAD locks promoted from rows to pages or whole relations under memory pressure (`max_pred_locks_per_*`), and read-only reports not declared `READ ONLY DEFERRABLE`.

    </details>

15. [Staff] Why is strict 2PL serializable, and why does it deadlock?
    <details><summary>Answer</summary>

    No lock is acquired after one is released, and all are released at commit, so conflicting operations are ordered by lock acquisition and the lock points give a serial order. Readers and writers wait for each other in both directions, so waits can cycle (two read-modify-writes deadlock on S→X upgrade); the engine finds the cycle in the wait-for graph and aborts a victim, or times out.

    **Follow-up:** Why do 2PL engines still need lock timeouts when they detect deadlocks? — The detector sees only its own locks: waits that cycle through an application lock, another service or another database are invisible to it, and long waits behind a slow transaction are not deadlocks but still wreck latency. A timeout bounds both.

    </details>

16. [Staff] Optimistic vs pessimistic concurrency control: when each?
    <details><summary>Answer</summary>

    Pessimistic when conflicts are likely and retries expensive (losers wait); optimistic when conflicts are rare and reads dominate (no blocking, aborts grow with contention). At 20 hot rows: 2PL 700 commits/1k ticks with 40% of time blocked, SI ~1,050 with 21% aborts, RC + `FOR UPDATE` on the rows to be written 1,215 and correct.

    **Follow-up:** 1% of rows take 90% of writes; what do you do? — Treat the hot rows differently: atomic single-statement updates, a queue or a per-row serializer for them, optimistic concurrency elsewhere; or remove the contention (split counters, batch increments).

    </details>

17. [Senior] Four ways to prevent a lost update on `balance`.
    <details><summary>Answer</summary>

    An atomic `UPDATE ... SET balance = balance - 100 WHERE id = ? AND balance >= 100` with a row-count check; `SELECT ... FOR UPDATE`; a version column compare-and-set retried on 0 rows; PostgreSQL REPEATABLE READ/SERIALIZABLE with a retry loop. Back it with `CHECK (balance >= 0)`.

    **Follow-up:** A transfer debits an account on shard A and credits one on shard B; which of the four still prevents the overdraft, and what is now missing? — All four still protect the debit, because each guards one row inside one shard's local transaction: the conditional `UPDATE`, the version compare-and-set, a single-row `FOR UPDATE` and SERIALIZABLE all work on shard A alone. What none of them gives is atomicity across shards: the debit can commit while the credit on B fails. You need two-phase commit (or a distributed SQL database doing it for you), or a saga: debit into a clearing/escrow row with an idempotency key, credit B, and compensate the debit if the credit fails, with reconciliation that the clearing account nets to zero.

    </details>

18. [Staff] Why are database connections expensive, and how big should a pool be?
    <details><summary>Answer</summary>

    A PostgreSQL connection is a forked process with its own memory and per-connection bookkeeping. Busy connections = throughput × transaction time (2,000/s × 5 ms = 10); Erlang C adds headroom: 19 connections give P(wait) < 1%, so 5,000 app threads behind transaction-mode PgBouncer need ~19 server connections.

    **Follow-up:** Traffic doubles to 4,000/s and, under the extra load, transactions slow from 5 to 10 ms; how big a pool now, and is that the right fix? — By Erlang C, 40 busy connections need ~57 for P(wait) < 1% (32 if transactions had stayed at 5 ms, 19 today). But if the slowdown comes from database contention (CPU, locks, I/O), more connections run more transactions at once and lengthen every one of them: a feedback loop. Keep the pool near what the database can execute in parallel (a small multiple of its cores), let the pooler queue the excess with a timeout, and fix the slow queries; Little's law tells you the busy count, not that the database can serve it.

    </details>

19. [Staff] Design seat reservation so a seat is never sold twice in a flash sale.
    <details><summary>Answer</summary>

    One row per seat; reserve with `UPDATE seats SET status = 'held', order_id = ?, hold_expires_at = now() + interval '10 minutes' WHERE event_id = ? AND seat_id = ? AND status = 'available'`: 1 row = success, 0 = taken. No read-then-write, so READ COMMITTED suffices and the lock lives microseconds. Payment confirms; a sweeper frees expired holds; a waiting room absorbs the burst ([`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md)).

    **Follow-up:** A hold expires while the payment confirmation is in flight and a sweeper runs; how does every step stay correct? — Every transition is a conditional `UPDATE` on the current state: confirm requires `status = 'held' AND order_id = ? AND hold_expires_at > now()`, the sweeper releases only expired holds, and a payment captured after losing the hold is refunded idempotently.

    </details>

20. [Staff] Design room booking with time ranges and no double booking.
    <details><summary>Answer</summary>

    "Check overlaps, then insert" is write skew via phantom under RC and SI. Best: a PostgreSQL exclusion constraint `EXCLUDE USING gist (room_id WITH =, during WITH &&)`. Otherwise SERIALIZABLE with retries, or lock *and update* the room (or per-day inventory) row first: under PostgreSQL REPEATABLE READ merely locking it is not enough (section 5) ([`../interviews/26-hotel-reservation.md`](../interviews/26-hotel-reservation.md)).

    **Follow-up:** Bookings move to a sharded database; how do you keep the exclusion constraint? — Shard by hotel so all of a room's bookings live on one shard and the constraint stays local; multi-hotel itineraries become sagas with compensation.

    </details>

21. [Staff] After adding an analytics job, disk usage grows and hot-table queries slow down. Why?
    <details><summary>Answer</summary>

    Its long transaction (or a replica with `hot_standby_feedback`) pins the vacuum horizon, so dead versions pile up: section 8 measured 13× more versions from one open snapshot. Move analytics to a replica without feedback or a warehouse, set `idle_in_transaction_session_timeout` and statement timeouts, alert on `age(backend_xmin)`.

    **Follow-up:** You cannot move the job; how do you bound the damage? — Break it into short transactions, set statement and idle-in-transaction timeouts, run it on a replica without `hot_standby_feedback` (accepting cancelled queries), and alert on the age of the oldest snapshot.

    </details>

22. [Staff] Deadlocks started after a deploy. How do you find and fix them?
    <details><summary>Answer</summary>

    Read the deadlock report (PostgreSQL logs both statements; InnoDB `SHOW ENGINE INNODB STATUS`). Usual causes: rows locked in different orders, a new read-then-update (upgrade), gap locks on inserts in MySQL. Fix with a consistent lock order, `FOR UPDATE` before modifying, smaller transactions, and a retry wrapper.

    **Follow-up:** In MySQL the deadlocks involve only `INSERT`s; how is that possible? — Duplicate-key checks: when an insert hits a duplicate key, InnoDB takes a *shared* lock on the index record. In the MySQL manual's three-session example, session 1 inserts a key, sessions 2 and 3 insert the same key and each gets an S lock while waiting; session 1 rolls back, and both now need an X lock that the other's S lock blocks: a deadlock. Lowering the isolation level does not remove this one (the S lock comes from the duplicate check, not from gap locking). Use `INSERT ... ON DUPLICATE KEY UPDATE` (which takes an exclusive lock on a duplicate instead of a shared one), insert in a consistent order, keep the transactions short, and retry on error 1213.

    </details>

23. [Staff] Users sometimes do not see the comment they just posted; reads go to replicas. Fix it.
    <details><summary>Answer</summary>

    Replication lag breaks read-your-writes. Read the user's recent data from the primary for a short window, or remember the commit LSN of their last write and read only from replicas that have replayed past it; monitor lag and fall back to the primary when it exceeds a bound ([`../replication/`](../replication/)).

    **Follow-up:** Clients move between regions mid-session; does the LSN approach still work? — Yes if the token travels with the client (a cookie or header with the last commit position) and positions are comparable (one primary): any region's replica waits until it has replayed past it or the read goes to the primary.

    </details>

24. [Principal] Your PostgreSQL primary is at 70% CPU, growing 5% per month. What do you do, in
    order?
    <details><summary>Answer</summary>

    After $t$ months the load is $0.70 \times 1.05^t$. Setting this to 1 and taking logarithms gives $t = \ln(1/0.7)/\ln(1.05) \approx 7$: it hits 100% in 7 months. First `pg_stat_statements` top queries, indexes, N+1s, pooling (often 2× in weeks); then replicas and caches; one instance size up buys a doubling, $\ln 2/\ln(1.05) \approx 14$ more months. Meanwhile start the long-lead work: vertical partitioning and a shard-aware data access layer; shard only if the trend outruns the biggest box.

    **Follow-up:** The 7-month runway assumed steady growth; a launch next quarter may triple writes. What changes? — The runway becomes weeks: load-test at 3×, move the launch's tables to their own database (vertical split), put non-critical writes behind a queue, add feature flags that throttle the launch, and pull the shard-aware data layer forward.

    </details>

25. [Principal] Payments ledger: PostgreSQL, DynamoDB, or Spanner/CockroachDB?
    <details><summary>Answer</summary>

    Start from invariants: atomic double-entry postings across accounts, no negative balances, idempotent and auditable movements: multi-row transactions with strong isolation. PostgreSQL (SERIALIZABLE or locked atomic statements, append-only postings, idempotency keys) serves most companies for years, sharded by account later. DynamoDB transactions are limited and make reconciliation queries painful. Spanner/CockroachDB when multi-region serializable writes are a day-one requirement and higher commit latency and cost are accepted ([`../interviews/17-payment-system.md`](../interviews/17-payment-system.md)).

    **Follow-up:** Two years later you operate in the EU and the US with data-residency rules; what changes? — Partition the ledger by legal entity and region so each region's postings stay local; cross-region transfers become sagas through clearing accounts; or use a distributed SQL database with regional tables pinned by locality.

    </details>

26. [Principal] A team proposes replacing PostgreSQL plus a nightly ETL with one HTAP database so
    dashboards are real-time. How do you decide?
    <details><summary>Answer</summary>

    Ask what freshness is needed and for whom, the query shapes (fixed aggregates or ad-hoc scans), the number of sources, and the risk to the OLTP SLO. HTAP (TiDB with TiFlash learner replicas, in-memory column copies) gives consistent, seconds-fresh analytics on one system, but it means migrating the system of record and sharing its failure domain and vendor. Cheaper first steps keep PostgreSQL: CDC into a column store (seconds to minutes of lag) or a replica dedicated to reporting. Choose the smallest change that meets a written freshness SLO, and pilot it with shadow traffic ([`../storage_engines/`](../storage_engines/) section 11).

    **Follow-up:** The CFO asks what 'real-time' is worth; how do you answer? — Price the decision latency: fraud losses or stock-outs per hour of delay, against the second copy, the migration's engineer-months and the risk. Usually only a few metrics need seconds; stream those and keep the rest batch.

    </details>

27. [Principal] A 300-engineer codebase at READ COMMITTED had two money-losing races this year.
    Plan?
    <details><summary>Answer</summary>

    Now: inventory read-check-write paths on money and inventory, convert to atomic conditional statements or `FOR UPDATE`, add `CHECK`/`UNIQUE`/exclusion constraints. Next: a shared transaction helper that retries `40001`/`40P01` with backoff and requires idempotent bodies; move money paths to SERIALIZABLE and measure aborts. Make it stick: interleaving tests, a lint for SELECT-then-UPDATE without a lock, a design-review checklist item, a named owner, and a postmortem template that asks "which isolation level, which anomaly?".

    **Follow-up:** Six months later the lint flags 400 SELECT-then-UPDATE paths; how do you prioritize? — By impact: money and inventory first, then by traffic; fix the top ones with atomic statements and interleaving tests, give the rest owners and a burn-down, and close low-risk ones with a written rationale instead of letting the warnings rot.

    </details>

## 17. Exercises

1. **Break first-updater-wins.** In `mvcc.hpp`, `MVCCStore::lock_for_write`, delete the
   `if (first_updater_wins(tx.level))` block and run `./run databases/transactions_check`. Predict
   first: which columns and checks fail, and does SSI still catch everything?
   <details><summary>Observed</summary>

   Four lines fail. "SI allows exactly the documented anomalies" (8/13 instead of 4: lost_update,
   atomic_increment, write_skew, phantom_skew, read_only, skew_for_update, booking_lock_row,
   booking_bump_row: even `UPDATE x = x + 1` and the `FOR UPDATE` fixes break, because a lock no
   longer implies a conflict check); "SERIALIZABLE (SSI): every history serializable" (20 of 250
   random histories not serializable); "READ COMMITTED: more anomalies than SNAPSHOT" (SI now
   breaks 166 of 250 vs RC's 135); "SI keeps every committed increment" (1,770 increments, final
   sum 1,178). Subtly, SSI's scripted column still passes (rw edges catch the lost update), but
   blind write-write conflicts in random histories are not rw-antidependencies.

   </details>
2. **Break predicate tracking.** In `MVCCStore::note_write`, drop the loop over `range_readers_`.
   Predict what the SSI column and the random histories do.
   <details><summary>Observed</summary>

   Two lines fail: "SSI allows exactly the documented anomalies" (2/13: phantom_skew and
   booking_lock_row, the double booking) and "SERIALIZABLE (SSI): every history serializable"
   (5 of 250 random histories, those with scans). The predicate-tracking negative control still
   passes (it already turns tracking off). The same bug as `range_locks = false` in `TwoPLStore`.

   </details>
3. **Break victim selection.** In `scheduler.hpp`, `Interleaver::drain`, change `std::max_element` to
   `std::min_element` so the oldest transaction in a cycle dies. Predict which checks fail, and
   explain why.
   <details><summary>Observed</summary>

   Only "deadlock broken by aborting the youngest; the others commit" fails; the other 33 lines,
   including every serializability check, pass: correctness survives, fairness does not (the
   oldest, longest transaction is the one that keeps dying, so long transactions can starve).

   </details>
4. **Cahill's refinement.** Abort a pivot only if its T_out committed first. Goal: fewer than the
   31 false-positive histories with still 0 anomalies; add a check that prints both. *Success:*
   "SERIALIZABLE (SSI): every history serializable" still 0 of 250, false-positive histories
   < 31 and total SSI aborts < 314 of 864 (SI alone aborts 216, the floor).
5. **Optimistic concurrency control.** Add `OCCStore` (Kung & Robinson backward validation: buffer
   writes; at commit abort if a transaction committed since your start wrote a key you read). Add it
   to `ENGINES` in `anomalies.hpp` and to `simulate` in `contention.hpp`; predict its column and
   where its throughput falls between SI and 2PL. *Success:* 0/13 anomalies in its column and 0
   non-serializable histories of 250; in the contention run of `transactions_check.cpp` section 8
   (8 clients, 20 hot rows, its seed; baseline 2PL 747 vs SI 1,077 commits per 1k ticks) its
   commits land between the two, with 0 time blocked (it never waits, it aborts). Section 10's
   numbers come from a different run (`make_figures.cpp`, 2,000 ticks), so compare against the
   check's numbers.
6. **Deadlock prevention.** Implement wait-die and wound-wait in `TwoPLStore` (timestamps =
   `tx.seq`); compare deadlocks, aborts and throughput at 20 hot rows with detection, and check that
   no wait-for cycle ever forms. *Success:* `find_cycle` finds no cycle after any step, both in
   250 random histories and in the contention run of `transactions_check.cpp` section 8 (8
   clients, 20 hot rows, its seed; baseline with detection: 747 commits per 1k ticks, 37% of
   time blocked, 290 deadlocks); every history still serializable; report your commits per 1k
   ticks and blocked time next to that baseline.
7. **InnoDB gap locks.** Give the `MYSQL REPEATABLE READ` engine a statement
   `scan_for_update(lo, hi)` that takes a range lock. Add an anomaly row "double booking with
   `FOR UPDATE` over the range": `wait` for InnoDB, still `ANOMALY` for PostgreSQL-style SI.
   *Success:* the new row reads exactly that, and the 13 existing rows still match `documented()`.
8. **PostgreSQL READ COMMITTED re-check.** Add a statement `update_if(key, min_value, delta)` that,
   like `UPDATE ... WHERE balance >= 100`, re-evaluates its condition on the newest version after
   waiting. Show with an anomaly row that the Flexcoin overdraft race disappears at READ COMMITTED.
   *Success:* the overdraft row is `ok` or `wait` at RC (never `ANOMALY`), and rewriting the
   contention increment as `update_if` takes RC from 459 of 1,770 increments lost (26%, the
   negative control of `transactions_check.cpp` section 4: 8 clients, 10 hot rows, 1,500 ticks)
   to 0.
9. **Partial and hash indexes.** Add both to `query_plan.hpp`; measure size and lookup cost against a
   full B-tree for a `status = 0` queue query, with a correctness check against the full scan.
   *Success:* 0 mismatches over 100 random queries; with 1% of 20,000 rows at `status = 0`, the
   partial index holds 200 entries instead of 20,000 (height 1 vs 2 at fan-out 200) and reads ≥ 1
   fewer index page per query, while heap pages are unchanged (Cardenas, section 2); the hash
   index serves `status = 0` with one bucket page but cannot serve `status < 2` or an `ORDER BY`.
10. **Bursty pools.** Add a 1-second burst at 2× the arrival rate to `pooling.hpp`; find the smallest
    pool keeping p99 wait under 5 ms and compare with the steady-state answer (19). Add a check.
    *Success:* Erlang C brackets the answer: at 2,000/s × 5 ms, 14 connections already keep the
    steady-state p99 wait under 5 ms (19 is the P(wait) < 1% answer) and 24 do at a sustained
    4,000/s; with 19 the burst is overloaded: it needs 20 connections, so the load per connection is
    20/19, more than 1, and the queue grows until the burst ends. Your simulated answer must fall in
    [20, 24]; `simulate_pool(4000, 5, c)` (a sustained 4,000/s) gives p99 2.6 ms with 25 connections
    and 457 ms with 19, a useful sanity check.
11. **Design: flash-sale inventory.** One-page design doc (templates in
    [`../principal/`](../principal/)) for 50,000 tickets sold in 10 minutes to 2 million users:
    seat model, reservation statement, isolation level, hold expiry, waiting room, primary failure
    mid-sale. Quote numbers from sections 10–11.
    Success criteria:
    - peak reservation writes/s derived from the sale shape (reference: 2 million users × ~1.5
      attempts in the first minute ≈ 50,000 requests/s at the edge; a waiting room admitting
      ~1,000 users/s caps reservation statements at ~1,000–2,000/s, of which at most 50,000
      succeed in total, 83/s on average);
    - the exact reservation statement and why it cannot oversell at the chosen isolation level;
    - connection-pool size from Little's law / Erlang C (section 11), with the arithmetic
      (reference: 2,000 statements/s × 5 ms = 10 busy connections, 19 for P(wait) < 1%);
    - what happens to in-flight holds if the primary fails mid-sale (RPO, RTO, rollback plan);
    - names the trade-off between hold length, abandonment and fairness.
12. **Design: from one PostgreSQL to shards.** A 6 TB primary at 75% CPU for a B2B SaaS: write the
    18-month plan (measurements, scale-up, vertical split, shard key, logical vs physical shard
    counts, double-write migration with verification and rollback, cross-tenant features) and
    compare it with moving to distributed SQL.
    Success criteria:
    - a CPU runway in months from the growth rate, with the arithmetic (reference: at 4% a month,
      solve $0.75 \times 1.04^t = 1$, so $t = \ln(1/0.75)/\ln 1.04 \approx 7.3$ months; one instance size
      up doubles the capacity and adds $\ln 2/\ln 1.04 \approx 17.7$);
    - the shard key and the share of queries that stay single-shard;
    - \$/month before and after for both options (sharded PostgreSQL vs distributed SQL);
    - blast radius of one shard failing, and the rollback plan at every migration step;
    - scores >= 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

## 18. Resources

- Berenson, Bernstein, Gray, Melton, O'Neil & O'Neil (1995), *A Critique of ANSI SQL Isolation
  Levels*, SIGMOD 1995.
- Adya (1999), *Weak Consistency: A Generalized Theory and Optimistic Implementations for
  Distributed Transactions*, PhD thesis, MIT.
- Fekete, O'Neil & O'Neil (2004), *A Read-Only Transaction Anomaly Under Snapshot Isolation*,
  SIGMOD Record; Fekete, Liarokapis, O'Neil, O'Neil & Shasha (2005), *Making Snapshot Isolation
  Serializable*, ACM TODS.
- Cahill, Röhm & Fekete (2008), *Serializable Isolation for Snapshot Databases*, SIGMOD 2008;
  Ports & Grittner (2012), *Serializable Snapshot Isolation in PostgreSQL*, VLDB 2012.
- Eswaran, Gray, Lorie & Traiger (1976), *The Notions of Consistency and Predicate Locks in a
  Database System*, CACM; Kung & Robinson (1981), *On Optimistic Methods for Concurrency Control*,
  ACM TODS; Härder & Reuter (1983), *Principles of Transaction-Oriented Database Recovery*, ACM
  Computing Surveys.
- Mohan, Haderle, Lindsay, Pirahesh & Schwarz (1992), *ARIES: A Transaction Recovery Method
  Supporting Fine-Granularity Locking and Partial Rollbacks Using Write-Ahead Logging*, ACM TODS
  (built in [`../storage_engines/`](../storage_engines/) section 13).
- Selinger et al. (1979), *Access Path Selection in a Relational Database Management System*,
  SIGMOD 1979.
- Gray & Reuter (1992), *Transaction Processing: Concepts and Techniques*; Kleppmann (2017),
  *Designing Data-Intensive Applications*, chapters 2, 3 and 7.
- Warszawski & Bailis (2017), *ACIDRain*, SIGMOD 2017.
- Corbett et al. (2012), *Spanner*, OSDI 2012; Verbitski et al. (2017), *Amazon Aurora*, SIGMOD
  2017; Taft et al. (2020), *CockroachDB*, SIGMOD 2020; Huang et al. (2020), *TiDB*, VLDB 2020.
- PostgreSQL documentation, *Transaction Isolation*:
  <https://www.postgresql.org/docs/current/transaction-iso.html>.
- MySQL documentation, *Transaction Isolation Levels* and *Consistent Nonlocking Reads*:
  <https://dev.mysql.com/doc/refman/8.0/en/innodb-transaction-isolation-levels.html>,
  <https://dev.mysql.com/doc/refman/8.0/en/innodb-consistent-read.html>.
- Kingsbury (2020), *Jepsen: PostgreSQL 12.3* (jepsen.io).
- Engineering posts of section 13: Uber (2016), Instagram (2011), Notion (2021), Figma (2023,
  2024), GitHub gh-ost (2016).
