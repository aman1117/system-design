# Storage engines: how a database turns `put(key, value)` into bytes that survive a power cut

Every database you will name in a design interview (Postgres, MySQL, Cassandra, DynamoDB,
RocksDB, Kafka, Prometheus, BigQuery) is, at the bottom, a *storage engine*: a few thousand
lines that decide how keys and values are laid out on disk, what happens when the power fails
halfway through a write, and how many disk reads a lookup costs. In this folder you build all
the classic designs from scratch: an append-only log with a hash index (Bitcask), an LSM-tree
with a write-ahead log, SSTables, bloom filters, leveled and tiered compaction and crash
recovery, LSM snapshots with sequence numbers, a B+tree with splits, merges, a buffer pool and
copy-on-write accounting, ARIES-style recovery (steal/no-force buffer pool, analysis, redo and
undo with compensation log records) for an update-in-place page store, and a column store with
dictionary, RLE and delta encodings. A simulated disk that loses unsynced bytes and tears the
last write lets the checks crash every engine hundreds of times, including in the middle of
recovery, and prove that recovery is correct. No RocksDB, no SQLite, no Parquet library: you
see every line.

> **Prerequisite:** [`../estimation/`](../estimation/) (latency numbers every engineer should
> know: you need the gap between a RAM access, an SSD read and a disk seek in your head).
> Nothing else; this is the first module of Part 2 and the foundation for
> [`../databases/`](../databases/) (indexes, transactions and MVCC sit on top of an engine),
> [`../replication/`](../replication/) (a replication log is a WAL shipped over the network),
> [`../messaging/`](../messaging/) (a Kafka partition is an append-only segmented log) and
> [`../probabilistic/`](../probabilistic/) (the full treatment of bloom filters).
>
> **Used by:** [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md)
> (the per-node engine of a Dynamo-style store),
> [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md)
> (segmented logs, fsync policy, retention),
> [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md) (an
> LSM-like time-series engine with columnar compression) and
> [`../interviews/22-search-engine.md`](../interviews/22-search-engine.md) (immutable index
> segments merged in the background, exactly like SSTables).

<!-- maths -->
> **Maths for this module:** [Ratios and amplification](https://github.com/aman1117/math/blob/main/units/README.md#ratios-and-amplification) (write, read and space amplification) · [Halving: logarithmic time](https://github.com/aman1117/math/blob/main/complexity/README.md#halving-logarithmic-time) (the height of a tree) · [Geometric sums](https://github.com/aman1117/math/blob/main/sequences_sums/README.md#geometric-sums) (LSM levels) · [Sorting and merging](https://github.com/aman1117/math/blob/main/complexity/README.md#sorting-and-merging) (compaction) · [Amortized cost](https://github.com/aman1117/math/blob/main/complexity/README.md#amortized-cost) (work that is paid later) · [Bloom filters](https://github.com/aman1117/math/blob/main/sketches/README.md#bloom-filters) (skipping files) · [Check digits and CRC](https://github.com/aman1117/math/blob/main/number_theory/README.md#check-digits-and-crc) (finding torn writes). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#storage_engines).
<!-- /maths -->

## Files

The `*.hpp` files hold the code. The `*.cpp` file of the same name is a small program that shows it at
work: `./run storage_engines/disk`, `./run storage_engines/lsm` and so on. (`./run` compiles a program
the first time.)

| File | What it teaches |
|------|-----------------|
| `disk.hpp` | `RealDisk` (real files, real `fsync`) and `SimDisk` (in memory, with a power-cut model: unsynced bytes lost, torn and garbage tails, unsynced directory entries vanish; `arm_crash(n, rng)` lets n mutating operations succeed and cuts the power in the next one). |
| `bloom.hpp` | `BloomFilter` (double hashing over one blake2b digest), `optimal_k`, `expected_fpr`, `measure_fpr`; a local copy of [`../probabilistic/`](../probabilistic/)'s filter. |
| `log_kv.hpp` | `SimplestDB` (scan the log on read) and `LogKV` (Bitcask): CRC + sequence number per record, tombstones, in-memory keydir, `merge()` with hint files, crash-safe recovery. |
| `lsm.hpp` | `LSMTree`: CRC-framed WAL with fsync policy (`always`, `every:N`, `never`), a sorted map as memtable, SSTables (blocks + sparse index + bloom + footer), atomic `MANIFEST`, leveled and size-tiered compaction, tombstones, range scans, WAL replay, `Stats` for R/W/space amplification, `get_explained()`. |
| `lsm_snapshots.hpp` | `SnapshotLSM`: sequence numbers, `snapshot()`/`release()`, reads at a snapshot, and the compaction rule that keeps one version per (key, snapshot stripe) and drops tombstones only at the bottom. |
| `btree.hpp` | `BPlusTree`: splits, borrow/merge deletes, leaf-linked range scans, `bulk_load`, LRU buffer pool (optionally pinning internal pages), page I/O counters, in-place vs copy-on-write write accounting, `check_invariants()`, `height_formula`. |
| `aries.hpp` | ARIES-style recovery: `StableStorage` (durable log, pages, master record, crash points), `ARIES` (STEAL/NO-FORCE pool, WAL rule, pageLSN, ATT, DPT, fuzzy checkpoints, CLRs, `recover()`), `Knobs` that remove one ingredient, `crash_test`, and the small `scenario()` that `aries.cpp` recovers step by step. |
| `columnar.hpp` | Row vs column layout on 200k events; dictionary, bit-packing, RLE, delta + zig-zag varints, zone maps, a vectorized predicate. |
| `compare.hpp` | One workload on every engine: write amp, I/Os per get / absent get / 20-key scan, space amp (the RUM conjecture measured). ~2 s. |
| `storage_check.cpp` | 32 checks in <1 s: engines vs a plain dictionary, 280 simulated power cuts, B+tree invariants, bloom FPR vs formula, encodings, LSM snapshots vs brute force, and 5 negative controls that must fail. |
| `recovery_check.cpp` | 16 checks in <1 s: `aries.hpp` under 1,500 random power cuts plus ~700 more inside recovery, idempotence, repeating history, bounded recovery, and 7 negative controls (no undo, no redo, no pageLSN test, no CLRs twice, no WAL rule, redo from the checkpoint). |
| `lsm_visual.cpp` | Terminal walkthrough of the real `LSMTree`: WAL → memtable → flush → compaction, a get walking the levels, a torn WAL tail recovered. |
| `make_figures.cpp` → `images/` | The 9 figures below, computed by running the code (~5 s; `./run storage_engines/make_figures recovery` redraws one). |

### Suggested order

1. Read sections 1–2 (the three costs and the hardware that sets them). Run
   `./run storage_engines/disk` (instant) to see a file that was fsynced yet vanished.
2. Read sections 3–4 and run `./run storage_engines/log_kv` (instant): a 2,000-write log
   that reads 52 KB per get, then Bitcask doing the same with one read.
3. Read section 5 (crash safety). Then run `./run storage_engines/lsm_visual` and press
   Enter through the seven steps; it is the whole LSM-tree in two minutes.
4. Read sections 6–8 with `lsm.hpp` open next to you (WAL, memtable, `write_sstable`,
   `_merge_write`, `get_explained`). Run `./run storage_engines/lsm` (~1 s).
5. Read section 9 and run `./run storage_engines/btree` (<1 s): 200k inserts, a 69.3%
   fill factor that matches $\ln 2$, and the buffer pool turning 4 reads per get into 1.3.
6. Run `./run storage_engines/lsm_snapshots` (instant; section 7's snapshot subsection) and
   `./run storage_engines/storage_check` (<1 s): every claim so far, checked.
7. Read section 10 and run `./run storage_engines/compare` (~2 s): one table that
   explains when to pick which engine.
8. Read sections 11–12 and run `./run storage_engines/columnar` (<1 s).
9. Read section 13 with `aries.hpp` open; run `./run storage_engines/aries` (instant: one
   crash recovered step by step) and `./run storage_engines/recovery_check` (<1 s).
10. Read section 14, the case studies (15), the principal lens (16) and the tips (17); then
    answer the interview questions (18) out loud and do the exercises (19).

To redraw the pictures: `./run storage_engines/make_figures`. Real files (the RealDisk
demos and the check) go to `storage_engines/out/` (gitignored) and are deleted afterwards.

---

## 1. What a storage engine does, and the three costs

A storage engine implements a tiny interface: `put(k, v)`, `get(k)`, `delete(k)`,
`scan(lo, hi)`, plus the promise that anything acknowledged survives a crash. (In the code here
`delete(k)` is called `erase(k)`, because `delete` is a C++ keyword.) Everything above the engine
(SQL, transactions, replication) is built on that interface. The engine has to answer three
questions, and each answer has a cost you can measure:

| Cost | Definition | Measured here as | Why you care |
|---|---|---|---|
| **Read amplification** (R) | work per lookup / the data actually wanted | disk reads per `get` / per range scan | p99 latency, IOPS budget |
| **Write amplification** (U, for *update*) | bytes written to the device / bytes the application wrote | `Stats::write_amp()`, device bytes / user bytes | throughput ceiling, SSD wear, cloud I/O bill |
| **Space amplification** (M, for *memory*) | bytes on disk / bytes of live data | `disk_bytes() / live` | storage cost, how much fits per node |

The **RUM conjecture** (Athanassoulis et al., EDBT 2016) says an access method can make at most
two of these cheap at once. You will measure it in section 10: our Bitcask log has write amp
2.2 but cannot do a range scan without reading every file; the leveled LSM-tree gets space amp
down to 1.4 but writes every byte ~16 times; the B+tree answers a 20-key range scan in 1.5
reads but rewrites a 4 KB page for a 51-byte update. There is no free lunch, only a choice of
which cost your workload can afford. That choice is what an interviewer means by "which
database would you use here and why".

Two families dominate:

- **Update-in-place** (B-trees): data lives in fixed pages at fixed places; an update finds the
  page and rewrites it. Reads are cheap and predictable; random writes are the cost.
- **Log-structured** (Bitcask, LSM-trees, Kafka, most time-series engines): never overwrite;
  append, then clean up in the background (merge/compaction). Writes are sequential and cheap;
  reads and background work are the cost.

## 2. The hardware: disks, flash, the page cache and `fsync`

**Why it matters.** Every design here reacts to two facts: random I/O costs far more than
sequential I/O, and a `write()` that returned is not on disk yet.

**Orders of magnitude** (typical, not a specific product; see [`../estimation/`](../estimation/)):

| Device | Random 4 KB read | Sequential | Random IOPS | Notes |
|---|---|---|---|---|
| DRAM | ~100 ns | tens of GB/s | n/a | volatile |
| NVMe SSD | ~10–100 µs | several GB/s | 10⁵–10⁶ | flash pages ~4–16 KB, erase blocks of MBs |
| SATA SSD | ~100 µs | ~0.5 GB/s (link-capped) | ~10⁴–10⁵ | same flash, slower bus |
| HDD (7,200 rpm) | ~5–10 ms | ~100–250 MB/s | ~100–200 | seek + half a rotation (4.2 ms) |
| Cloud block volume | ~0.5–2 ms | provisioned | provisioned | a network hop to replicated storage |

The HDD arithmetic is the origin of log-structured storage: 100 random 4 KB reads per second
move $100 \times 4\text{ KB} = 0.4$ MB/s while the same disk streams ~200 MB/s, a **500×** gap.
SSDs remove the seek, but flash still punishes scattered writes:

- Flash is written in **pages** (~4–16 KB) but erased only in **erase blocks** of many pages
  (MBs). The **flash translation layer** writes each update to a fresh page and remaps it; its
  **garbage collector** later copies still-valid pages out of a block before erasing it. Those
  copies are **device-level write amplification** on top of your engine's, and they wear the
  flash (drives are rated in drive-writes-per-day).
- Large sequential writes of data that dies together (an SSTable deleted after compaction, a
  log segment dropped by retention) invalidate whole erase blocks and keep that copying low;
  random in-place page updates scatter invalid pages everywhere.

**The page cache and `fsync`.** `write()` copies bytes into the OS page cache and returns; Linux
writes dirty data back later (after ~30 s by default, `vm.dirty_expire_centisecs = 3000`), and a
power cut loses whatever is still cached. `fsync(fd)` blocks until the file's data and metadata
are on stable storage: tens of microseconds on enterprise SSDs with power-loss protection,
milliseconds on consumer SSDs and HDDs. Three subtleties bite real systems:

1. **The directory is a file too.** A new or renamed file is durably *named* only after an
   `fsync` of its directory: in `./run storage_engines/disk`, `b.log` is written and
   fsynced, then vanishes after the crash.
2. **Torn writes.** A write larger than the device's atomic unit (often 4 KB) can be half
   applied: detect with checksums; repair with a second copy (section 9).
3. **`fsync` errors are not retryable.** On Linux a failed writeback can leave pages marked
   clean, so a retried `fsync` "succeeds" without the data; crash and recover from the log
   instead (the PostgreSQL case study).

**`O_DIRECT`** bypasses the page cache so the engine's buffer pool is the only cache. InnoDB
deployments commonly use it; PostgreSQL has traditionally used buffered I/O next to its
`shared_buffers`. It needs aligned buffers and loses OS read-ahead. `SimDisk::crash()` models
the lost page cache, the missing directory entries and the torn writes; the log-structured
engines here write through it. **When not to care:** data you can rebuild (a cache, see
[`../caching/`](../caching/)) needs no fsync at all.

## 3. The simplest database: an append-only log

**The problem.** You need a key-value store by tonight. The simplest correct design:

```cpp
// log_kv.hpp, SimplestDB
void put(const std::string& key, const Value& value) { disk.append(file, encode_record(++seq, key, value)); }
Value get(const std::string& key) {
    Value found;
    for (const LogRecord& r : scan_records(disk.read_all(file)))
        if (r.key == key) found = r.value;  // keep the LAST value: later records win
    return found;
}
```

One sequential append per write, no read-before-write: a Kafka partition, a database WAL and an
event store are this at their core. A delete is appended too, as a *tombstone* (value length
`0xFFFFFFFF`). Every record is `crc32 | seq | key len | value len | key | value`: the CRC finds
a torn tail after a crash, the sequence number says which copy of a key is newer.

**The cost.** `get` reads everything: after 2,000 writes over 500 keys, **one get reads 52,426
bytes, the whole log** (`./run storage_engines/log_kv`), and the log grows forever. The two
fixes define the field: an **index** (section 4: hash; section 6: sorted files) and
**compaction** (sections 4 and 7). **Use it as-is** for data read sequentially or replayed in
full (logs, audit trails, event streams); **not** for point reads.

## 4. A hash index: Bitcask

**The problem.** Keep the append-only write path, but make `get` one disk read.

**The mechanism.** An in-memory hash table, the **keydir**, maps each key to where its latest
value lives: `(file, value offset, value length, seq)`. This is Bitcask, the engine Basho built
for Riak (Sheehy & Smith, 2010):

```cpp
// log_kv.hpp, LogKV
Value get(const std::string& key) {
    const auto e = keydir.find(key);
    if (e == keydir.end()) return std::nullopt;  // absent keys cost ZERO disk reads
    const Location& at = e->second;
    return disk.read(at.file, at.offset, at.length);  // exactly one I/O
}
```

The active file is closed ("rolled") at a size limit and never modified again. **Merge**
reclaims garbage: copy the live records of all immutable files into fresh files plus **hint
files** (key, seq, offset, length; no values) for a fast restart, fsync them and the directory,
and only then delete the old files. A crash in between leaves duplicates, never a loss; the
sequence numbers pick the newest copy on recovery.

**The numbers** (`./run storage_engines/log_kv`): 20,000 writes over 2,000 keys leave 81
files, 1,323,829 bytes on disk for 131,571 live bytes (**space amplification 10.1×**); 100 gets
cost exactly 100 reads; one merge brings space amp to 1.00×; a restart from the hint files
rebuilds all 1,907 keys.

![Bitcask merge](images/bitcask_merge.svg)

**What to look at:** left, 40,000 overwrites of 5,000 keys with a merge whenever more than 50%
of the bytes are dead: the footprint climbs from ~0.36 MB (live data) to ~0.7 MB and a merge
drops it back, 7 times. Right, the threshold $d$ (the share of dead bytes that starts a merge)
trades space for writes: merging at 20% dead keeps space amp at 1.14× for write amp 8.0; at 80%
dead, write amp is 1.58× but space 2.89×. At 90% no merge ran at all: 40,000 writes over 5,000
keys leave at most 1 − 5,000/40,000 = 87.5% dead, so that point only shows a log that still grows.

**Where the curve comes from.** Take $d = 0.5$. A merge leaves only live bytes. The files are 50%
dead again when as many new bytes have arrived as there are live ones; then the next merge copies
the live bytes. So every new byte causes one copied byte. In general, files with a dead share $d$
hold $\text{live} / (1-d)$ bytes, so $\text{live} \cdot \frac{d}{1-d}$ of them are new since the last
merge, and the merge copies $\text{live}$ bytes. With $h$ = bytes of a record per byte of its key and
value (an 18-byte header in front of ~53 bytes here):

```math
\text{WA} \approx h \cdot \left(1 + \frac{\text{copied}}{\text{new}}\right) = h \cdot \left(1 + \frac{1-d}{d}\right) = \frac{h}{d}, \qquad h \approx \frac{18 + 53}{53} \approx 1.34
```

That is 2.7 at $d = 0.5$ (measured 2.97) and 6.7 at $d = 0.2$ (measured 7.97). The measured values
are higher because a merge also writes a 32-byte hint entry for every record it copies, which the
formula leaves out.

**Trade-offs.** **Every key lives in RAM**: roughly the key plus a few tens of bytes per entry in
a C implementation, so one billion 20-byte keys need ~50–60 GB per node. **No range scans**: a
hash has no order (38 reads for a 20-key scan in section 10, versus 1.5 for a B+tree).
**Start-up time** grows with the key count (hint files make it one sequential read).
**Use it** for point lookups on keys that fit in RAM (sessions, a blob index); **not** for many
small keys, ranges, or keys that outgrow memory. Sorted files fix that next.

## 5. Crash safety: the write-ahead log, fsync, checksums and torn writes

**The problem.** The process can die at any byte (OOM kill, deploy, power cut). After restart
the engine must hold every write it acknowledged, and a crash halfway through a flush or a
compaction must not leave a file list that points at a half-written file.

**The mechanism: log first, then change, then acknowledge.** Postgres, InnoDB, RocksDB and SQLite
(WAL mode) all follow the **write-ahead logging** rule: before durable state changes, append a
record describing the change to a sequential log and `fsync` it; only then acknowledge.
Recovery replays the log, stopping at the first record whose length or CRC is wrong (a torn
tail): everything after it is untrustworthy (`decode_wal` in `lsm.hpp`).

```cpp
// lsm.hpp, LSMTree::_write (abridged)
const std::string record = encode_wal_record(op, key, value.value_or(""));
disk.append(wal_name, record);  // crc32 | length | op | key length | key | value
++unsynced;
if (sync_every > 0 && unsynced >= sync_every) {
    disk.fsync(wal_name);  // the write is durable (acked) only after this
    unsynced = 0;
}
_mem_insert(key, value);
```

Three rules the check enforced while this code was written:

1. **Never append after a torn tail.** New, acknowledged records would land after the garbage,
   and the next replay would stop at the garbage and drop them. `_recover` flushes what it
   replayed and starts a fresh WAL (real engines truncate at the last valid record).
2. **Publish file sets atomically.** The `MANIFEST` (list of live SSTables) is replaced by
   write temp file, fsync, `rename`, fsync the directory: recovery sees the old list or the new
   one, never a mix. Files not in it are orphans of an interrupted flush and are deleted.
3. **Sync the directory after creating a WAL**, before acknowledging writes into it.

```mermaid
sequenceDiagram
    participant C as Client
    participant E as Engine in lsm.hpp
    participant W as WAL file
    participant M as Memtable in RAM
    participant S as SSTable and MANIFEST
    C->>E: put(k, v)
    E->>W: append CRC-framed record
    E->>W: fsync (or every N writes)
    E->>M: insert k, v (sorted)
    E-->>C: ack (durable from here on)
    Note over E,M: later, when the memtable is full
    E->>W: create next WAL, fsync directory
    E->>S: write sorted file, fsync it
    E->>S: write MANIFEST.tmp, fsync, rename, fsync directory
    E->>W: delete the old WAL (now redundant)
```

**Proving it.** `storage_check.cpp` makes `SimDisk` fail at a random mutating operation, recovers,
and compares with the allowed states (everything acknowledged, plus maybe the write in flight):

```
  OK   fsync every write: recover == all acked writes (+ maybe the one in flight)  (120 crashes: 87 in WAL, 22 in SSTable, 9 in manifest, 2 in dir; 0 wrong)
  OK   torn WAL tails detected by CRC and discarded  (82 of 120 recoveries cut a torn/garbage tail)
  OK   periodic fsync every 8 writes: recover == some prefix >= last fsync  (120 crashes, 0 wrong)
  OK   negative control: WAL without fsync loses acknowledged writes  (46 of 60 crashes lost acked data (219 keys))
  OK   negative control: no WAL at all loses the whole memtable  (48 of 60 crashes lost acked data)
```

**The price: fsync policy.** An fsync costs tens of microseconds to milliseconds:

| Policy | How it works | Lost on power cut | Examples |
|---|---|---|---|
| fsync per commit | ack after the record is fsynced | nothing acked | Postgres default, InnoDB `innodb_flush_log_at_trx_commit=1`, Redis `appendfsync always` |
| **group commit** | concurrent committers share ONE fsync | nothing acked | Postgres and InnoDB under concurrency |
| periodic fsync | ack now, fsync every N writes or T ms | up to N writes / T ms | Redis `everysec`, Cassandra `commitlog_sync: periodic`, `lsm.hpp` `every:N` |
| no fsync | rely on OS writeback (or on replicas) | up to ~30 s of writes | Kafka's defaults rely on replication instead |

Group commit is the one to remember: with a 1 ms fsync, one commit per fsync caps at ~1,000
commits/s; 50 commits sharing each fsync give ~50,000/s with no durability loss, for at most
one fsync of extra latency.

![Durability vs fsync policy](images/durability.svg)

**What to look at:** left, acknowledged writes lost per power cut (40 crashes per policy):
0.0 with an fsync per write; 1.1 / 3.5 / 12.8 with an fsync every $N$ = 4 / 16 / 64 writes; 42 with a
never-fsynced WAL; 70 with no WAL (the whole memtable). A first guess for the middle bars is
$(N-1)/2$: the crash comes after 0, 1, ... or $N-1$ unsynced writes with equal chance, so 1.5 for
$N = 4$. The real loss is smaller, partly because every memtable flush, here every 2 KB, also
makes all earlier writes durable. Right, the price: 1,090 fsyncs per 1,000 writes for full
durability (the extra 90 are flushes and manifest swaps) versus 337, 147 and 104. Group commit
needs concurrency, so it is not on the chart; it gets the right-hand bars of the periodic
policies with the left-hand bar of "fsync every write".

**Replication changes the equation:** a write acknowledged by 3 replicas in different failure
domains needs 3 simultaneous crashes to be lost, which is why Kafka relaxes local fsync (limits:
correlated power loss, the same bug everywhere; see [`../replication/`](../replication/)).
**When not to use a WAL:** derived data you can rebuild (caches, search indexes, materialized
views) and bulk loads, which fsync the finished files once.

## 6. SSTables and LSM-trees

**The problem.** Bitcask needs every key in RAM and cannot scan ranges. Files **sorted by key**
fix both: a **sparse index** needs one entry per *block*, not per key (with 4 KB blocks of
100-byte records, 40× less memory: 1 billion keys = 25 million blocks × ~30 B ≈ 0.75 GB), and a
range scan becomes a sequential read. But writes arrive in random order. The **log-structured
merge-tree** (O'Neil et al., 1996; popularized by Bigtable in 2006) sorts in memory, writes
sorted files sequentially, and merges them in the background.

**The write path.** A put goes to the WAL and into the **memtable**, a sorted in-memory structure
(a skip list in LevelDB/RocksDB, a `std::map` here). When full (RocksDB's default
`write_buffer_size` is 64 MB; ours is 4 KB so you can watch), it becomes **immutable**, a new
memtable and WAL take over, and it is written out as one **SSTable** in level 0:

```cpp
// lsm.hpp, write_sstable (abridged)
for (const Entry& e : entries) {  // already sorted
    if (block.empty()) first_key = e.key;
    block += encode_entry(e);
    // Cut a data block (4 KB in RocksDB, 512 B here): block + crc32; remember (first key, offset, length).
    if (std::ssize(block) >= block_size) emit();
}
...
disk.append(name, index + bloom + footer);  // sparse index, bloom filter, fixed footer
disk.fsync(name);                           // durable BEFORE the manifest names it
```

Opening an SSTable reads its footer, index and bloom filter (kept in RAM), and one block to learn
the largest key; a lookup then costs **at most one block read per file**. SSTables are immutable,
which makes caching, backup (copy the file), replication and lock-free reads simple.

```mermaid
flowchart TD
    P["put / delete"] --> WAL["WAL append + fsync"]
    WAL --> MEM["memtable (sorted, RAM)"]
    MEM -->|"full"| IMM["immutable memtable"]
    IMM -->|"flush: sequential write"| L0["L0: overlapping SSTables, newest first"]
    L0 -->|"compaction when 4 files"| L1["L1: sorted run, 10x budget"]
    L1 -->|"compaction when over budget"| L2["L2: sorted run, 100x budget"]
    G["get(k)"] --> MEM
    MEM -.->|"miss"| IMM
    IMM -.->|"miss"| L0
    L0 -.->|"miss: bloom + index"| L1
    L1 -.->|"miss: bloom + index"| L2
```

**The read path** goes newest to oldest and stops at the first hit (a tombstone means deleted):

```cpp
// lsm.hpp, LSMTree::get_explained (abridged)
for (std::size_t level = 0; level < levels.size(); ++level)
    for (const SSTable* t : _candidates(level, key)) {   // all of L0 (its files overlap), at most one below
        const Lookup result = t->get(disk, key, stats);  // key range -> bloom -> index -> 1 block
        if (result.found) {
            out.value = result.value;
            return out;
        }
    }
```

From `lsm_visual.cpp`, after two flushes and a compaction: `get('grape')` = memtable miss,
L0 `bloom: no`, L1 `bloom: maybe -> 1 block read -> hit`; `get('kiwi')` (deleted and
compacted away) = memtable miss, L0 `bloom: no`, and no L1 file's range covers it: zero reads.

**Range scans** cannot use bloom filters; `scan()` merges one sorted stream per overlapping source
with a heap (`merge_newest`: the newest wins ties) and skips tombstones, so its cost grows with the
number of runs (6.5 reads per 20-key scan leveled, 14 tiered, section 10).

**The numbers** (`./run storage_engines/lsm`: 60,000 writes over 20,000 keys, 10% deletes,
4 KB memtable, 512 B blocks, 10 bloom bits per key):

| Policy | WA (incl. WAL) | WA (SSTables) | files | levels / runs | space amp | I/O per get | files probed per get |
|---|---|---|---|---|---|---|---|
| leveled | 14.96 | 13.68 | 287 | 4 levels | 1.42 | 0.92 | 5.22 |
| tiered | 6.65 | 5.38 | 10 | 10 runs | 2.54 | 1.02 | 8.12 |

A get *probes* 5–8 files (range and bloom, in RAM) but *reads* about one block: bloom filters
absorb the read amplification, while each user byte becomes ~15 device bytes (section 7). On
real files (`RealDisk`) the same code does 5,000 writes, close and reopen in about a second.

**When not to use an LSM-tree:** read-mostly, scan-heavy workloads (a B+tree is simpler and more
predictable), or data that fits in RAM (a hash map plus a snapshot).

## 7. Compaction: leveled vs tiered, and the life of a tombstone

**The problem.** Without compaction L0 gains a file per flush: reads probe them all and
overwritten values and tombstones are never reclaimed. Compaction is the LSM-tree's garbage
collector: a streaming k-way merge (`merge_newest`) keeping the newest version of each key. Its
policy decides which of R, U, M you pay. The subtle line is when a tombstone may go:

```cpp
// lsm.hpp, LSMTree::_merge_write
if (e.value == TOMB && (opt.drop_tombstones_anywhere || !may_exist_below(e.key))) {
    ++stats.tombstones_dropped;
    return;  // safe: nothing older can exist below
}
```

A tombstone shadows older values below; drop it early and the key comes back. The check's
negative control (`drop_tombstones_anywhere = true`) resurrects **230 deleted keys** (448 wrong
reads); the correct engine dropped 775 tombstones and none survive in the bottom level.

**Leveled** (LevelDB, RocksDB's default, Cassandra LCS): L0 holds overlapping flushed files; at a
trigger (4 files, RocksDB's default `level0_file_num_compaction_trigger`) L0 is merged into the
overlapping part of L1. Each level $i \ge 1$ is one sorted run of non-overlapping files with a
budget $\text{base} \cdot f^{i-1}$ (RocksDB: 256 MB, $f = 10$; ours: 16 KB, 10); an
over-budget level pushes one file (round-robin) into the next. The next level is $f$ times larger
but covers the same keys, so a file that moves down overlaps up to $f$ files there (about $f/2$
while that level is still filling), and all of them are rewritten. With $L$ levels, counting L0, a
byte moves down $L - 1$ times:

```math
\text{WA}_{\text{leveled}} \approx \underbrace{1}_{\text{WAL}} + \underbrace{1}_{\text{flush}} + (L - 1) \cdot \left(\tfrac{f}{2}\text{ to } f\right)
```

For $f = 10$ that is 12–22 with 3 levels and 17–32 with 4. Space is cheap: the last level holds
~90% of the data, and the levels above it add at most a tenth, a hundredth, and so on:

```math
\text{space} \approx 1 + \tfrac{1}{f} + \tfrac{1}{f^2} + \dots = 1 + 0.1 + 0.01 + \dots = 1.111\dots = \tfrac{10}{9}
```

(RocksDB's dynamic level sizing keeps the last level that full, Dong et al., CIDR 2017.) Reads
probe every L0 file plus one file per level.

**Size-tiered** (Cassandra STCS, RocksDB "universal"): merge $T$ similar-size runs into one run of
the next tier. Each byte is rewritten once per tier. The number of tiers is at most how often you
must multiply one memtable by $T$ to get the whole data size $N$: that is the logarithm with base $T$.
In the figure below, 2 MB of writes fill 570 memtables of 4 KB; with $T = 4$ that makes at most
$\log_4 570 = 4.6$ tiers. Measured, a record was rewritten only 3.3 times: the newest runs have not
climbed to the top yet, and overwritten keys disappear on the way. On the other side every copy also
stores headers, an index and a filter, 1.22 times the data. Together: 1.25 (WAL) + 1.22 (flush) +
3.3 × 1.22 (merges) = 6.5.

```math
\text{WA}_{\text{tiered}} \approx 2 + \log_T\frac{N}{\text{memtable}}, \qquad \text{runs to probe} \le (T - 1) \cdot \log_T\frac{N}{\text{memtable}}
```

Cheap writes, but a key can sit in every run, reads probe more runs, and merging the largest tier
needs free space equal to its inputs (STCS's rule of thumb: keep up to half the disk free).

![Write and space amplification](images/write_amplification.svg)

**What to look at:** 40,000 random writes over 20,000 keys (~2 MB). Left: leveled write
amplification climbs as levels are added (14.5× at fan-out 10) while tiered flattens at ~6.5×.
Fan-out 4 (13.3×) writes *less* than fan-out 10: more levels, each move cheaper; a smaller
multiplier trades space and reads for writes. Right: leveled space amp settles at 1.39×
(fan-out 10) and 1.54× (fan-out 4), above the ideal 1.11 and 1.33 because of 6-byte entry headers,
bloom filters and indexes; tiered is a sawtooth reaching ~2× before each big merge.

| Policy | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Leveled | one sorted run per level, ×10 | space ~1.1, few files per read | WA 10–30 | read-heavy or space-bound; the default |
| Size-tiered | merge $T$ similar runs | WA ≈ number of tiers | space up to 2×+, more runs, huge merges | write-heavy, insert-mostly |
| Time-window (TWCS) | tiered within time buckets only | expired buckets dropped as whole files | time-ordered TTL data only | metrics, logs, events |
| Hybrid | e.g. tiered L0, leveled below | tunable | more knobs | after measuring both |

**Distributed tombstones.** A Cassandra replica that missed a delete still holds the old value;
purge the tombstone before repair copies it there and repair resurrects the value. So tombstones
live at least `gc_grace_seconds` (10 days by default), and delete-heavy patterns (queues, bulk
deletes) make reads wade through them (the Discord case study). Range tombstones help.

**Write stalls.** If compaction falls behind, L0 piles up and engines throttle writers (RocksDB
slows, then stops writes at configurable L0 and pending-compaction thresholds). Sustainable
ingest ≈ compaction bandwidth / WA: 300 MB/s at WA 15 is ~20 MB/s of user writes per node.
**When not to compact:** data that expires by age (drop whole files) and bulk loads (write the
bottom level directly, like RocksDB's `IngestExternalFile`).

### Snapshots and sequence numbers: MVCC on an LSM-tree

**The problem.** A backup, a long scan or a transaction's reads need one point-in-time view while
writes and compactions continue. Locking out writers is unacceptable, and so is copying terabytes.

**The mechanism.** Every write gets a global, increasing **sequence number**, and the engine stores
internal keys `(user key, seq)` (RocksDB packs a 56-bit sequence number and a type byte after the
user key). A **snapshot is just a number** $S$: a read at $S$ returns the newest version with
seq $\le S$, and costs nothing to create. The price is paid by compaction, which may no longer
keep only the newest version. The open snapshots cut the sequence numbers into *stripes*: with
snapshots at 5 and 9, the stripes are 1–5, 6–9, and 10 and later. Inside one stripe only the
newest version of a key is visible to anybody:

```cpp
// lsm_snapshots.hpp, SnapshotLSM::_gc (the versions of one key, newest first; abridged)
const u64 stripe = stripe_of(v->seq);  // the first snapshot that sees this version
if (stripe == last_stripe) continue;   // a newer version hides it from every reader
...
// A tombstone with nothing older below it hides nothing.
while (bottommost && !kept.empty() && kept.back().value == TOMB) kept.pop_back();
```

`./run storage_engines/lsm_snapshots`: 21,000 writes of 1,000 keys leave **1,000** versions
after a full compaction, but **2,000** while one early snapshot is open: each open snapshot can
pin one extra version of every key overwritten after it. The check reads every open snapshot
through random flushes and partial compactions (38,640 reads, 0 wrong), shows that a full
compaction keeps exactly the versions brute force says some reader can see (712 = 712), and its
negative control, a compaction that ignores snapshots, returns 17,970 wrong snapshot reads.

**MVCC on LSM engines.** MyRocks implements consistent reads with RocksDB snapshots. CockroachDB
(on Pebble) and TiKV (on RocksDB) go further and put an MVCC timestamp in every key
(`key@ts`), so versions are ordinary keys, visible to SQL time-travel reads and garbage-collected
after a retention window (CockroachDB's `gc.ttlseconds`). Same trade-off as PostgreSQL's vacuum
horizon ([`../databases/`](../databases/) section 8): **a long-lived snapshot is space
amplification and slower scans**. For a backup, prefer a *checkpoint* (RocksDB hard-links the
immutable SSTables): compaction keeps running and the backup only delays deleting old files.

## 8. Bloom filters and the LSM read path

**The problem.** A get for an absent key reads one block from every file whose key range covers
it: 5–10 random reads to say "not found". Absent-key lookups are common: existence checks,
insert-if-absent, dedup, joins.

**The mechanism.** Each SSTable carries a bloom filter: $m$ bits, $k$ hash functions; `add` sets
$k$ bits and `might_contain` says "maybe" only if all are set (false positives possible, false
negatives never). Adding $n$ keys sets a random bit $kn$ times; one bit is missed every time, and so
still 0, with probability $(1 - \frac{1}{m})^{kn} \approx e^{-kn/m}$ (here $e \approx 2.718$, and
$\ln$ is the logarithm with base $e$). An absent key gets a wrong "maybe" when its $k$ bits all happen
to be 1; this is the false-positive rate (FPR):

```math
\text{FPR} \approx \left(1 - e^{-kn/m}\right)^{k}, \qquad k^{\ast} = \frac{m}{n} \ln 2, \qquad \text{FPR}(k^{\ast}) = 2^{-k^{\ast}} \approx 0.6185^{m/n}
```

**Why $k^{\ast}$ is best.** Too few hash functions test too little; too many fill the filter with
ones. Let $x = e^{-kn/m}$ be the share of zeros. Then $k = -\frac{m}{n} \ln x$, and
$\ln \text{FPR} = k \ln(1 - x) = -\frac{m}{n} \ln x \cdot \ln(1 - x)$. Swapping $x$ and $1 - x$
changes nothing, and there is only one lowest point
([proof](https://github.com/aman1117/math/blob/main/sketches/README.md#bloom-filters)). So it must be in
the middle, $x = \frac{1}{2}$: a filter works best when half of its bits are set. From $e^{-kn/m} = \frac{1}{2}$ follows $k = \frac{m}{n} \ln 2$.

10 bits per key: $k^{\ast} = 6.9 \to 7$ and FPR $= (1 - e^{-0.7})^7 = 0.0082$, or 0.82%, for 1.25 bytes
per key whatever the key size. Each extra 4.8 bits per key divides the FPR by 10, because
$0.6185^{4.8} = 0.1$. One hash call per key, split in two (Kirsch & Mitzenmacher, 2006):

```cpp
// bloom.hpp, BloomFilter::might_contain
const auto [h1, h2] = two_hashes(key);  // one blake2b digest -> two 64-bit halves
for (int i = 0; i < k; ++i) {
    const u64 p = (h1 % m + i * (h2 % m)) % m;           // (h1 + i * h2) mod m: the i-th "hash function"
    if (!(bits[p >> 3] & (1 << (p & 7)))) return false;  // definitely absent
}
return true;  // maybe present
```

![Bloom filter FPR](images/bloom_fpr.svg)

**What to look at:** left, measured rates (5,000 keys, 100,000 probes) sit on the formula from 1
to 16 bits per key: 14.7% at 4 bits, 2.1% at 8, 0.84% at 10, 0.05% at 16; with the optimal $k$
memory alone sets the FPR ($0.6185^{m/n}$, dotted). Right, at 10 bits per key the FPR is flat
from $k = 5$ to $9$ (0.82% at $k^{\ast} \approx 7$) and 9.5% at $k = 1$: being off by one or two
from $k^{\ast}$ costs almost nothing.

![Read cost and bloom filters](images/read_cost.svg)

**What to look at:** left, absent-key gets on trees built from 30,000 random writes: without
filters the leveled tree reads 2.73 blocks per get and the tiered one 8.0 (one per covering
run); at 10 bits per key, 0.029 and 0.076: ~100× less, ~10× per 5 bits as predicted. Right, as
the tree grows the unfiltered cost is a sawtooth tracking L0 files and runs, while the filtered
cost stays near zero. Wasted reads per absent get ≈ (files probed) × FPR.

**Present keys gain too.** A present key sits in one run, but the lookup asks the newer runs first,
and the filters skip those: reads ≈ 1 + (newer runs probed) × FPR instead of 1 + (newer runs
probed). On the trees of section 10 such a get reads 1.04 blocks (leveled) and 1.06 (tiered); without
filters it reads 4.08 and 7.70. Only range scans gain nothing.

Name these refinements: **Monkey** (Dayan et al., SIGMOD 2017) gives small upper levels more
bits per key and the huge last level fewer, minimizing total FPR for fixed memory. (One more bit per
key costs $n_j$ bits on a level with $n_j$ keys, and cuts that level's rate $p_j$ by a fixed share. At
the best split every bit buys the same, so $p_j / n_j$ is equal on all levels.) RocksDB's
**Ribbon filters** save memory for CPU; **prefix bloom filters** serve scans within a prefix; the
**block cache** makes many "1 I/O" reads free.

## 9. B+trees: pages, fan-out, splits and the buffer pool

**The problem.** You want a small, *predictable* number of I/Os per read, efficient range scans,
and no background compaction competing with traffic. Bayer and McCreight's B-tree (1972) and
its B+tree variant (values only in leaves, leaves linked) are the default answer in InnoDB,
PostgreSQL, SQL Server, Oracle, SQLite and most file systems.

**The structure.** Fixed-size **pages** (4 KB SQLite default, 8 KB PostgreSQL, 16 KB InnoDB).
Internal pages hold up to `order − 1` separators and `order` child pointers; leaves hold keys
and values (whole rows in InnoDB's primary index) plus a pointer to the right sibling; all
leaves are at the same depth.

```mermaid
flowchart TD
    R["root: 40, 80"] --> A["internal: 10, 25"]
    R --> B["internal: 55, 70"]
    R --> C["internal: 90"]
    A --> L1["leaf 1, 5, 8"]
    A --> L2["leaf 10, 17, 22"]
    A --> L3["leaf 25, 31"]
    B --> L4["leaf 40, 48, 52"]
    C --> L5["leaf 80, 85"]
    L1 -.->|"next"| L2
    L2 -.->|"next"| L3
```

(Some leaves omitted.) A lookup reads one page per level; a range scan descends once, then
follows the sibling pointers.

**Height math.** With $b$ keys per leaf, $N$ keys fill $N/b$ leaves. Each level above has $f$ times
fewer pages than the one below it ($f$ is the fan-out). Example: with $f = 500$, two internal levels
reach $500 \times 500 = 250{,}000$ leaves and three reach 125 million, so $10^7$ leaves need three.
This number is the logarithm with base $f$, rounded up; here
$\log_{500} 10^7 = \ln 10^7 / \ln 500 = 2.59$. Add one level for the leaves:

```math
\text{height} = 1 + \left\lceil \log_f \frac{N}{b} \right\rceil, \qquad N = 10^9,\ b = 100,\ f = 500:\ 1 + \lceil 2.59 \rceil = 4
```

`./run storage_engines/btree` prints, for one billion keys at 100 per leaf: fan-out 16 → 7 levels,
100 → 5, 500 → 4, 1,000 → 4. With 16 KB pages the fan-out is in the hundreds, so **four levels index
a billion rows**, and the internal levels are tiny: $10^7/500 = 20{,}000$ pages (320 MB) above 160
GB of leaves. Cache them and every lookup costs **one** disk read.

**Insert and split.** Insert into the leaf; on overflow split it into two half-full pages and
push a separator up (which may split the parent; a root split adds a level, the only way the
tree grows taller):

```cpp
// btree.hpp, BPlusTree::_split_leaf (abridged)
const std::size_t mid = left.keys.size() / 2;
Page& right = _new(true);
right.keys.assign(left.keys.begin() + mid, left.keys.end());
right.values.assign(left.values.begin() + mid, left.values.end());
left.keys.resize(mid), left.values.resize(mid);
right.next = std::exchange(left.next, right.id);  // left -> right -> left's old neighbour
return {right.keys[0], right.id};                 // the separator is COPIED up (it stays in the leaf)
```

An internal split *moves* the middle separator up. Deletes borrow from a sibling or merge two
siblings; the root collapses when it has one child. (Many production B-trees only reclaim
completely empty pages and accept some bloat.)

**Fill factor.** After random inserts leaves are on average $\ln 2 \approx 0.693$ full (Yao, 1978):
`btree.hpp` measures **69.3%** on 200,000 inserts. Why not 75%, halfway between a fresh page (half
full) and a full one? Because the tree keeps growing, there are always more young pages than old
ones: a page of fill $x$ turns up with weight $1/x^2$. The average is then the area under
$x \cdot 1/x^2 = 1/x$ from $\frac{1}{2}$ to 1, which is $\ln 1 - \ln \frac{1}{2} = \ln 2$. So
B-trees carry ~1.44× space amplification from slack; a **bulk load** (what `CREATE INDEX` does)
packs leaves to 100%: 3,226 pages instead of 4,704, height 3 instead of 4. Append-only keys would
leave pages half full with 50/50 splits, so engines split the rightmost page unevenly; PostgreSQL
B-tree indexes default to a fill factor of 90% to leave room for updates.

![B+tree height and buffer pool](images/btree_height.svg)

**What to look at:** left, height grows in steps of $\log_f N$. Internal pages are only ~69% full
too, so the real fan-out is about 0.69 × order: 11 for order 16, 44 for order 64. With it the
formula meets all eight measured heights of `btree.hpp` (order 16: 3, 4, 5, 6 levels at 300, 3k,
30k, 300k keys; order 64: 2, 3, 3, 4), and 1 billion keys need 4–5 levels at order 256–1,024. Right,
page reads per get on a 100,000-key tree of height 3: no cache costs 3; internal pages are only
**2.5%** of the tree, and pinning them gives **0.99** reads per get with a 3% pool, while a plain
LRU of the same size gives 1.47 because random leaf reads keep evicting internal pages. That is why
InnoDB's LRU inserts new pages at a midpoint and PostgreSQL's clock sweep counts usage. Beyond that,
each extra 1% of RAM saves ~1% of reads under uniform access, far more under skew.

**Writes, WAL and torn pages.** An update dirties one leaf (1.05 pages per insert including splits);
the page is written back at a checkpoint and the redo log provides durability (and, because the pool
may write pages that hold uncommitted changes, an undo log too: section 13). Costs: a 51-byte update
eventually rewrites a 4–16 KB page unless other updates share it before the checkpoint (34.7× write
amplification in section 10), and a 16 KB page can be **torn**. InnoDB writes pages to a
**doublewrite buffer** first; PostgreSQL logs a **full-page image** on the first change after each
checkpoint (`full_page_writes`).

**Copy-on-write B-trees** (LMDB, btrfs) never overwrite: an update copies the leaf and each
ancestor up to the root, and publishing the new root is the atomic commit. No WAL, no recovery,
and old roots are lock-free snapshots for readers (LMDB's single writer runs alongside them).
The price is the path copy: **3.02 pages per insert vs 1.05 in place** at height 3, and write
amplification 286× for one-update transactions vs 34× with 1,000 updates per transaction.

**When not to use a B+tree:** small random updates dominating on flash (an LSM-tree writes
several times fewer bytes), or append-only time-series data (time-partitioned logs are simpler
and cheaper).

## 10. Write, read and space amplification: the RUM conjecture, measured

**The question behind "Cassandra or Postgres?"** is which cost the workload can afford.
`compare.hpp` runs one workload on every engine (load 20,000 keys in random order, then 40,000
uniformly random overwrites; 11-byte keys, ~40-byte values):

| Engine | Write amp | I/O per get | I/O per absent get | I/O per 20-key scan | Space amp |
|---|---|---|---|---|---|
| Bitcask log (merge at 50% dead) | **2.19** | 1.00 | **0.00** | 38.00 (every file) | 2.54 |
| LSM leveled (fan-out 10, 10 bloom bits) | 15.75 | 1.04 | 0.05 | 6.53 | **1.41** |
| LSM tiered (T = 4) | 6.69 | 1.06 | 0.07 | 13.96 | 2.55 |
| B+tree in-place (4 KB pages, checkpoint every 1k ops, redo log) | 34.68 | 1.00 | 1.00 | **1.49** | 2.01 |
| B+tree copy-on-write, 1 update per transaction | 286.41 | 1.00 | 1.00 | 1.49 | 2.01 |
| B+tree copy-on-write, 1,000 updates per transaction | 33.98 | 1.00 | 1.00 | 1.49 | 2.01 |

(In-RAM structures are warm: keydir; SSTable indexes and blooms; B+tree internal pages, here
1.84 bytes of RAM per key.)

![RUM measured](images/rum.svg)

**What to look at:** left, nobody reaches the bottom-left corner. Bitcask writes least (2.2×) but
pays in space (2.5×) and scans (38 reads); leveled LSM has the best space (1.4×) and pays in writes
(16×); tiered moves left (6.7×) and up (2.5×); the B+tree has by far the best scans (1.5 reads,
marker size) and the worst writes (35×; 286× for one-update CoW transactions). Right, present-key
gets cost ~1 I/O everywhere, so point-read latency does not decide; absent keys (0, ~0.05, 1) and
range scans (a 25× spread) do. Caveats: B+tree write amp falls when updates share pages before a
checkpoint (skewed or sequential keys) and rises with 16 KB pages; its space amp of 2.01 is
$1/0.695$ (leaf fill) × 65 B per slot (4,096 B / 63 keys) ÷ 47.5 live bytes per key × 1.02 (9
internal pages over 457 leaves) $= 1.44 \times 1.37 \times 1.02$. The live record averages 47.5 B,
not 51, because some keys are never overwritten and keep their 14-byte load value. One random
overwrite misses a given key with probability $1 - \frac{1}{N}$, so all $2N$ of them miss it with
probability $(1 - \frac{1}{N})^{2N} \approx e^{-2} \approx 0.135$: 13.5% of the keys. LSM numbers
grow by ~5–10 per extra level. The order is robust, the absolute values are not constants.

| | LSM-tree | B+tree |
|---|---|---|
| Write pattern | sequential (WAL, flush, compaction) | random page writes + sequential redo log |
| Write amplification | 5–30, tunable | page / record size per flushed page + log + doublewrite |
| Space | compact; immutable blocks compress well | ~30% split slack; page compression awkward |
| Point read | ~1 I/O with blooms; more CPU | 1 I/O with internal pages cached |
| Range scan | merge across runs | contiguous leaves |
| Latency | compaction spikes and write stalls | steady; checkpoint and split blips |
| Examples | RocksDB, Cassandra, ScyllaDB, HBase, Bigtable | InnoDB, PostgreSQL, SQL Server, SQLite, LMDB |

If the working set fits in RAM, reads come from memory and only CPU and write amplification
differ. Measure your key distribution, value size and read/write ratio before migrating.

The middle of the triangle is occupied too: **Bε-trees** (TokuDB, BetrFS) give each internal
node a message buffer flushed downward in batches, buying LSM-like write cost with B-tree range
scans. The conjecture's real message: you choose a *point* on the trade-off curve.

## 11. Column stores: OLTP vs OLAP

**The problem.** OLTP reads and writes a few whole rows by key (ms, row stores: B+tree or LSM).
OLAP scans a few columns of millions of rows (seconds, bound by bytes scanned and CPU per value):
`SELECT SUM(amount) FROM events WHERE country = 'IN'` needs 2 of 6 columns, yet a row store
reads every byte of every row.

**The mechanism.** Store each column contiguously (Parquet, ORC, BigQuery, Snowflake, ClickHouse,
Redshift, DuckDB). A query reads only its columns, and single-typed columns encode very well,
often filterable without decoding: **dictionary** ('IN' → 1), **bit-packing** (20 countries in 5
bits), **RLE** (value, count), **delta + varint** (sorted timestamps → 1-byte deltas), **zone
maps** (min/max per row group: skip groups), and **vectorized execution** over batches instead of
row-at-a-time interpretation (MonetDB/X100, Boncz et al., CIDR 2005).

```cpp
// columnar.hpp, ColumnStore::sum_where_country (abridged)
const int code = _code_of(country);  // compare 1-byte codes, not 16-byte strings
i64 total = 0;
for (i64 i = 0; i < n; ++i)
    if (country_codes[i] == code) total += amount[i];
return {total, sizes.at("country") + sizes.at("amount")};  // bytes read: 2 columns
```

**The numbers** (`./run storage_engines/columnar`, 200,000 events; bytes):

| Column | Raw | Encoded | Encoding |
|---|---|---|---|
| event_id | 1,600,000 | 200,000 | delta + varint |
| ts | 1,600,000 | 200,004 | delta + varint |
| user_id, amount | 800,000 each | 800,000 each | plain |
| country | 3,200,000 | 125,040 | dictionary + 5-bit packing |
| device | 1,600,000 | 50,013 | dictionary + 2-bit packing |
| **total** | **9,600,000** | **2,175,057** | 4.4× smaller |

Sort order matters: the country column has 175,258 runs in time order but **20** once sorted by
country (hence ClickHouse's `ORDER BY` key and Vertica's sorted projections). A zone map lets a
5,000-row time window read 1 of 20 row groups. The vectorized count (a loop over the code column
that compares 16 or more codes with one CPU instruction) ran about 40× faster than a row-at-a-time
loop on the same machine.

![Row vs column](images/row_vs_column.svg)

**What to look at:** left, bytes the query reads: 9.6 MB (rows), 4.0 MB (two raw columns),
0.93 MB (two encoded columns, **10× fewer**): reading only two columns saves 2.4×, and encoding them
saves another 4.3×. Right, strings with few distinct values shrink 26–32× and sorted integers 8×.
`user_id` and `amount` do not shrink at all: every value is about equally likely (high *entropy*), so
no value deserves a shorter code. Compression follows the data distribution, not the format.

**Parquet** splits a file into large row groups, each column into a *column chunk* of encoded and
compressed pages, with schema and min/max statistics in the footer; nested data is shredded with
the repetition/definition levels of Google's Dremel. **Writes** are the weak spot (one row touches
every column file), so column stores buffer writes in a row-oriented store and merge them in
batches (C-Store, Stonebraker et al., VLDB 2005; ClickHouse MergeTree parts): an LSM-tree again.
**Not for OLTP**: keep the system of record in a row store and feed analytics by CDC or batch
export ([`../stream_processing/`](../stream_processing/)).

### HTAP: a row copy and a column copy of the same data

**The problem.** The CDC-to-warehouse pipeline adds minutes to hours of lag and a second system to
operate; some products (fraud dashboards, inventory analytics) want analytics on data that is
seconds old. **Hybrid transactional/analytical processing** keeps both formats inside one
database, fed from the same log:

| Design | How the column copy is fed | Isolation from OLTP | Freshness | Examples |
|---|---|---|---|---|
| Columnar **replicas** | the row store's replication log; columnar replicas are non-voting Raft *learners* | separate machines; analytics never sit on the write quorum | a read first asks the leader for its commit index and waits until the learner has applied it: consistent, slightly delayed | TiDB with TiFlash (VLDB 2020) |
| Columnar **index or cache** next to the rows | maintained by the same engine on the same node | shares CPU and memory with OLTP (use read replicas to separate) | immediate | AlloyDB's columnar engine, Oracle Database In-Memory, SQL Server columnstore indexes on rowstore tables |

The optimizer picks row or column access per query, so one SQL query can use both. **Costs:** a
second copy of the data (memory for the in-memory variants), write work to maintain it, and a
harder capacity model. **When not to:** if minutes of staleness are fine, or the analytics join
many sources, CDC into a warehouse or lakehouse ([`../stream_processing/`](../stream_processing/))
is simpler and isolates the blast radius completely.

## 12. Indexes beyond the B-tree, and compression

**Secondary indexes** map a column to the primary key (InnoDB: two descents) or to a physical
row location (PostgreSQL heap tuple IDs: an update that moves a tuple touches every index, the
Uber case study). In an LSM-tree an index is another key space (`value#pk`), and updates need a
read-before-write to delete the old entry. Composite, covering and partial indexes:
[`../databases/`](../databases/).

| Index | Structure | Good for | Not for | Where |
|---|---|---|---|---|
| Hash | hash table | point lookups | ranges, prefixes | Bitcask, Memcached, PostgreSQL hash |
| Inverted | term → sorted posting list | full text, tags | arbitrary ranges | Lucene ([`../search_geo/`](../search_geo/)) |
| Spatial | R-tree, or geohash/S2/H3 cells as 1-D keys | nearby, intersects | exact keys | PostGIS ([`../search_geo/`](../search_geo/)) |
| Bitmap | bitset per value (e.g. Roaring) | low-cardinality AND/OR filters | high cardinality, frequent updates | analytics engines |

Lucene is an LSM-tree in disguise: buffered documents flush as immutable *segments*, queries
search all segments, background merges combine them, and deletes are bitmaps until a merge.

**Compression** works per *block* (4–64 KB) so random access survives. LZ4/Snappy are fast;
Zstd trades CPU for ratio (a common LSM setup: fast codec on upper levels, strong on the last
level where ~90% of the data sits). Immutable SSTables compress once; B-tree pages change size
on every update, which is why page compression is awkward in update-in-place engines.
Domain encodings win big: Facebook's Gorilla (VLDB 2015) stores timestamps as delta-of-deltas
(100, 110, 120, 131 has deltas 10, 10, 11 and second deltas 0, 1: almost always zero or tiny)
and values as XORs of consecutive floats, about **1.37 bytes per point** on average instead of
16; Prometheus uses the same idea
([`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md)). For large
values, *key-value separation* (WiscKey, FAST 2016) keeps values in a log outside the LSM-tree so
compaction stops rewriting them; beyond ~1 MB, use an object store
([`../blob_storage/`](../blob_storage/)).

## 13. Recovery for update-in-place engines: ARIES

**The problem.** The LSM-tree of section 5 never overwrites a file, so recovery is "replay the
WAL into a memtable". A B+tree engine (section 9) changes pages in place, and its buffer pool, not
the transaction, decides when a dirty page goes to disk. Two policy choices (Härder & Reuter,
1983) decide what a crash can leave behind:

| | **FORCE**: write all of a transaction's pages at commit | **NO-FORCE**: commit = one log flush |
|---|---|---|
| **NO-STEAL**: never write a page holding uncommitted data | no undo, no redo; but commit costs random page writes, the pool must hold every active transaction's pages, and a crash halfway through the forced writes leaves a partial commit unless pages are shadowed (copy-on-write, LMDB) | redo only |
| **STEAL**: any dirty page may be written at any time | undo only | **undo + redo: ARIES**, the fast corner |

Every serious update-in-place engine picks STEAL/NO-FORCE: commit is one sequential log append
(shared by group commit, section 5) instead of one random write per page touched, and a
transaction may touch more pages than fit in memory. The bill arrives at recovery: disk can hold
changes of transactions that never committed (STEAL, so **undo**) and lack changes of
transactions that did (NO-FORCE, so **redo**). ARIES (Mohan et al., ACM TODS 1992) is the
standard answer; DB2 and SQL Server implement it and InnoDB follows the same plan.

**The bookkeeping.** Every log record has an **LSN**; an update record carries the page, the
before image (undo) and after image (redo), and the transaction's previous LSN (**prevLSN**, a
backward chain per transaction). Every page carries the **pageLSN** of the last record applied to
it. In memory the engine keeps the **transaction table** (ATT: lastLSN, status) and the **dirty
page table** (DPT: page → **recLSN**, the first LSN that dirtied it since it was last written).
One rule ties them to the disk:

```cpp
// aries.hpp, ARIES::_write_back: the WAL rule, run whenever the pool evicts or cleans a page
if (knobs.wal_rule) flush_log(f.lsn);  // WAL: the log reaches disk before the page
st.write_page(page, f, phase);
f.dirty = false;
dpt.erase(page);
```

**Fuzzy checkpoints.** Writing every dirty page at a checkpoint would stall the system, so ARIES
writes `BEGIN_CKPT`, keeps working, then writes `END_CKPT` holding copies of the ATT and DPT, and
points a master record at the begin record. No page is flushed. The log before the
smallest of three LSNs (the begin record's, the smallest recLSN in the DPT, and the first LSN of the
oldest active transaction) can never be needed again and is truncated (`end_checkpoint`). Background page cleaning is what advances
min recLSN.

**Recovery: three passes.**

```mermaid
flowchart LR
    MR["min recLSN<br/>(often before the checkpoint)"] --> BC["BEGIN_CKPT<br/>(master record points here)"]
    BC --> EC["END_CKPT<br/>ATT and DPT copies"]
    EC --> TL["rest of the durable log"]
    TL --> CR["crash"]
    A["1 Analysis: forward from BEGIN_CKPT<br/>rebuild ATT and DPT, find losers"] -.-> BC
    R["2 Redo: forward from min recLSN<br/>repeat history, losers included"] -.-> MR
    U["3 Undo: backward, largest LSN first<br/>one CLR per undone change"] -.-> CR
```

1. **Analysis** starts at the checkpoint, loads its ATT and DPT, and scans forward: a record of
   an unknown transaction adds it, `COMMIT` marks it a winner, `END` removes it, and an update to
   a page not in the DPT adds the page with recLSN = this LSN. Transactions left without
   `COMMIT` are the **losers**.
2. **Redo repeats history** from the smallest recLSN: for each update or CLR, redo it unless the
   page is not in the DPT, or the LSN is below its recLSN (the page was written after this change),
   or **pageLSN ≥ LSN** (the change is already on the page). That last test makes redo
   **idempotent**: doing it twice gives the same result as doing it once. "Set x to 5" is idempotent
   by itself; "add 3 to x" is not, and needs the test. Losers' changes are redone too, so undo
   starts from the exact pre-crash state; that is what lets ARIES lock records rather than pages,
   with winners and losers interleaved on one page.
3. **Undo** rolls back all losers in one backward pass, always taking the largest LSN still to
   undo. Each undone change writes a **compensation log record** (CLR) whose `undoNextLSN` is the
   undone record's prevLSN:

```cpp
// aries.hpp, ARIES::_undo (abridged)
rec.undo.apply(f.slots[rec.slot]);
t.last = _append({.kind = Rec::Clr, .txn = txn, .prev = t.last, .page = rec.page, .slot = rec.slot,
                  .redo = rec.undo, .undo_next = rec.prev});
f.lsn = t.last;  // the undo is itself a logged, redo-able change
...
} else if (rec.kind == Rec::Clr) {
    next = rec.undo_next;  // skip everything this CLR already undid
}
```

CLRs are redo-only: a crash in the middle of undo is followed by a recovery that *redoes* the CLRs
and continues from the last `undoNextLSN`, so each change is undone exactly once and the log grows
by at most one CLR per loser change however often the machine crashes. Normal `ROLLBACK` uses the
same code.

**Structure modifications: nested top actions and logical undo.** Before-image undo works for a
slot inside a page, not for a B+tree split (section 9). Loser T1 inserts key 42 into leaf L, which
splits into L and L′; committed T2 then inserts into L′. Undoing the split page by page would
rebuild the old L and orphan T2's committed key. So ARIES runs the split as a **nested top
action**: ordinary redo/undo records, then a *dummy CLR* whose undoNextLSN is T1's LSN from just
before the split. A later rollback jumps over the split (the tree keeps its new, valid shape); a
crash *before* the dummy CLR leaves an unfinished split, which undo reverses page by page to a
consistent tree. The insert itself is undone **logically**: "delete key 42", re-traversing the
tree because the key may now live on L′; the CLR names the page actually changed. Redo stays
strictly page-oriented, only undo may be logical (ARIES/IM, Mohan & Levine, SIGMOD 1992). InnoDB
gets the same effect from mini-transactions (a split is one atomic group of redo records, never
undone; row changes are undone logically from undo logs); PostgreSQL logs a split atomically and
lets the next inserter finish one whose parent downlink was never added (an incomplete-split
flag). `aries.hpp` updates fixed slots, so it never needs this; the B+tree of section 9 would.

**One crash, recovered step by step** (`./run storage_engines/aries`; three pages of two
slots, a two-frame pool):

```
Durable log at the crash:                           Disk pages (pageLSN, slots):
  1 UPDATE     T1 p0[0] set 10                        p0: (8, [10, 3])
  2 UPDATE     T2 p1[0] add 5                         p1: (2, [5, 0])
  3 BEGIN_CKPT                                        p2: (4, [0, 7])
  4 UPDATE     T1 p2[1] set 7
  5 END_CKPT   ATT=[1, 2] DPT={1: 2, 2: 4}
  6 COMMIT     T1
  7 END        T1
  8 UPDATE     T2 p0[1] add 3
  9 UPDATE     T3 p1[1] set 99
 10 ABORT      T3
 11 CLR        T3 p1[1] set 0 undoNext=None
 12 END        T3
 13 UPDATE     T2 p2[0] add 4
Analysis from LSN 3: 1 loser (T2).
Redo from min recLSN = 2: 3 redone (1 of them the loser's: repeating history), 3 skipped by pageLSN, 0 by recLSN.
Undo: 3 change(s) of T2 rolled back with CLRs.
 14 CLR        T2 p2[0] add -4 undoNext=8
 15 CLR        T2 p0[1] add -3 undoNext=2
 16 CLR        T2 p1[0] add -5 undoNext=None
 17 END        T2
Database after recovery: [10, 0, 0, 0, 0, 7]        (T1's two writes, nothing else)
```

STEAL is visible on disk: T2's uncommitted `add 3` and `add 5` were written by evictions, and
only undo removes them. The redo pass replays the aborted T3's update *and* its CLR (history
repeated exactly), plus T2's last change, which undo then compensates.

**Proving it.** `recovery_check.cpp` runs random concurrent transactions (strict locking on
slots, set and add updates, commits, rollbacks, background page writes, fuzzy checkpoints) and
cuts the power at a random durable action; recovery itself is cut at random points and recovered
again:

```
  OK   ARIES: recovered == committed writes after every crash  (1,500 crashes, 3,755 commits, 1,769 aborts, 1,217 losers rolled back; 0 of 500 trials wrong)
  OK   crashes during recovery are recovered from too (CLRs, idempotent redo)  (705 crashes inside recovery: 457 in checkpoint, 195 in undo, 53 in redo; 0 of 500 trials wrong)
```

Recovering three times in a row equals recovering once (100 of 100 histories), redo replayed
1,460 loser updates that undo then removed, and redo scanned 17 of the 48 LSNs written on average.

![ARIES negative controls and checkpoint interval](images/recovery.svg)

**What to look at:** left, the same 200 crash trials with one ingredient removed. Redo-only recovery
leaves stolen uncommitted pages on disk (96% end wrong); undo-only loses committed changes still in
the pool (85.5%); redo without the pageLSN test applies `add 3` twice (99.5%), yet the check shows
physical `set` images survive it: **pageLSN is what makes physiological and logical redo
idempotent**. Undo without CLRs fails 61.5% (83 of 200 even when recovery is never interrupted:
repeated history redoes a rolled-back transaction whose undo was never logged); no WAL rule, 74.5%;
redo from the checkpoint instead of min recLSN, 12%, the rarest and most dangerous. Right, 1,500
actions then a power cut: a checkpoint every ~15 records keeps analysis and redo at ~21 records and
the durable log at ~78; with none, recovery scans all ~850. Checkpoints and page cleaning set redo
time; the longest loser sets undo time.

**Recovery time in numbers.** Redo time ≈ WAL bytes since min recLSN ÷ replay rate, plus random page
reads. Assume 50 MB/s of WAL, a checkpoint every 5 minutes and replay at 200 MB/s: up to ~15 GB, ~75
s of redo plus page reads. Undo is proportional to the losers' work: MySQL's manual warns that
rolling back an interrupted transaction can take three or four times as long as it ran. So cap
transaction size, clean pages in the background, and for an RTO of seconds fail over to a replica
instead of waiting for crash recovery.

**Not everyone undoes.** The undo pass exists because pages hold uncommitted data in place:

| Engine | What a crash can leave on disk | Undo | Redo | Checkpoint |
|---|---|---|---|---|
| ARIES (DB2, SQL Server), InnoDB | stolen uncommitted changes, missing committed ones | logged undo (CLRs; InnoDB's undo logs are themselves redo-logged) | from min recLSN / the checkpoint LSN | fuzzy |
| PostgreSQL | uncommitted tuple *versions* in heap pages | **none**: a tuple is visible only if its creating transaction is marked committed in `pg_xact`, and a crashed one never is; `VACUUM` removes the dead versions later | WAL from the last checkpoint's REDO point, with full-page images | writes every dirty buffer, spread over the interval |
| SQL Server with Accelerated Database Recovery (2019) | versions in a persistent version store | logical revert, near-instant | from the checkpoint | fuzzy |
| LSM (`lsm.hpp`; RocksDB's default write-committed transactions) | only committed writes reach the memtable | none | WAL replay into a memtable | flush + MANIFEST |

PostgreSQL moved the undo cost into MVCC: dead versions, vacuum, bloat and the vacuum horizon of
[`../databases/`](../databases/) section 8. **When not to reach for ARIES:** you will rarely
implement it; you need it to explain why commit latency is one log flush, why recovery time
depends on checkpoints and the longest transaction, and why PostgreSQL needs vacuum.

## 14. Choosing a storage engine

```mermaid
flowchart TD
    Q["What does the workload need?"] --> A{"Scans over few columns<br/>of many rows?"}
    A -->|"yes"| COL["Column store<br/>Parquet, ClickHouse, BigQuery"]
    A -->|"no"| B{"Append-only,<br/>read in order?"}
    B -->|"yes"| LOG["Segmented log<br/>Kafka, WAL, TSDB blocks"]
    B -->|"no"| C{"All keys fit in RAM,<br/>point lookups only?"}
    C -->|"yes"| HASH["Log + hash index<br/>Bitcask"]
    C -->|"no"| D{"Write-heavy or<br/>space-bound on SSD?"}
    D -->|"yes"| LSM["LSM-tree<br/>RocksDB, Cassandra, ScyllaDB"]
    D -->|"no"| BT["B+tree<br/>Postgres, InnoDB, SQLite"]
```

| If you need | Pick | Watch out for |
|---|---|---|
| Millions of small writes/s per cluster | LSM-tree (7) | compaction debt, stalls, tombstones |
| Point lookups, keys in RAM, large values | Bitcask-style log (4) | RAM per key, no ranges |
| Transactions, joins, range scans, steady p99 | B+tree RDBMS (9) | random writes, splits, bloat |
| Analytics over billions of rows | column store (11) | slow single-row writes |
| Time-series metrics | time-partitioned LSM-like TSDB + Gorilla encoding (7, 12) | label cardinality |
| Embedded, read-mostly, snapshots | copy-on-write B+tree, LMDB (9) | single writer |

In an interview: workload first ("write-heavy, reads mostly hit the last day, point lookups by
user"), then the engine, then the cost you accept ("~15× compaction write amplification, so we
provision disk bandwidth for it").

## 15. Case studies

### Google Bigtable: the LSM-tree goes mainstream

- **Context:** Bigtable served structured data for many Google products (the paper names web
  indexing, Google Earth and Google Finance) as tablets on tablet servers, on top of GFS.
- **Problem:** high write throughput on a file system that is good at appending and reading
  immutable files and bad at in-place updates.
- **What they did:** sections 5–8: commit log + memtable; *minor compactions* flush memtables to
  SSTables (blocks, typically 64 KB, plus a block index loaded at open); *merging* compactions
  bound the file count; a *major* compaction rewrites everything and finally drops deleted
  data; optional bloom filters skip disk reads for absent rows. Each tablet server writes **one**
  commit log for all its tablets (fewer files), and recovery sorts it by tablet first. `lsm.hpp`
  is a one-tablet toy.
- **Trade-off / what it cost:** reads merge several SSTables; the shared log complicates recovery.
- **Lesson for your interviews:** "Memtable plus immutable sorted files turn random writes into
  sequential ones; compaction and bloom filters buy back the reads."
- **Source:** Chang et al., *Bigtable: A Distributed Storage System for Structured Data*, OSDI 2006.

### Meta: RocksDB and MyRocks replace InnoDB for the social graph

- **Context:** RocksDB was forked from LevelDB at Facebook for server workloads on flash; MyRocks
  is MySQL on RocksDB. Meta migrated its main MySQL tier for the social graph (UDB) to it.
- **Problem:** the fleet was bound by flash space and endurance, not CPU: InnoDB leaves pages
  partly empty (section 9), compresses pages awkwardly and rewrites whole pages per update.
- **What they did:** leveled compaction tuned for space (dynamic level sizing, space amp near
  1.1), stronger compression on the bottom level, bloom filters, and a long migration with shadow
  traffic and data checks. They reported roughly halving storage versus compressed InnoDB, with
  much lower write amplification.
- **Trade-off / what it cost:** more CPU for compaction and compression, more tuning knobs,
  behaviour differences from InnoDB.
- **Lesson for your interviews:** "For space-bound OLTP on flash an LSM engine can halve storage;
  the price is CPU and compaction management: a \$/GB decision."
- **Source:** Matsunobu, Dong & Lee, *MyRocks: LSM-Tree Database Storage Engine Serving
  Facebook's Social Graph*, VLDB 2020; Dong et al., *Optimizing Space Amplification in RocksDB*,
  CIDR 2017.

### Discord: tombstones in Cassandra, then ScyllaDB

- **Context:** messages moved from MongoDB to Cassandra in 2016 (described in a 2017 post),
  partitioned by `(channel_id, time bucket)`; the cluster grew from 12 nodes in 2017 to 177 nodes
  holding trillions of messages by 2022.
- **Problem:** about six months after the move, reading a channel whose messages had been
  bulk-deleted meant scanning millions of tombstones (section 7): one channel with a single
  live message took 20 s to load, with constant 10 s stop-the-world GC pauses. By 2022, hot
  partitions, compaction falling behind and GC pauses made latency unpredictable and on-call
  heavy.
- **What they did:** first: cut the tombstone lifetime (`gc_grace_seconds`) from 10 to 2 days, since
  repairs ran nightly, and stopped scanning empty buckets. In May 2022 they moved to ScyllaDB (a
  Cassandra-compatible LSM engine in C++, no JVM GC, shard per core), described in a 2023 post,
  behind Rust data services that coalesce identical concurrent reads. They report 177 Cassandra
  nodes becoming 72 ScyllaDB nodes, and p99 historical-message reads going from 40–125 ms to about
  15 ms. Fittingly, the migration stalled at 99.9999% on token ranges full of never-compacted
  tombstones until they compacted them.
- **Trade-off / what it cost:** migrating trillions of rows, new services to own; still an
  LSM-tree, so tombstones and compaction still need design.
- **Lesson for your interviews:** "An LSM delete is a write that reads must step over until
  compaction; design partitions and tombstone lifetimes for delete-heavy patterns."
- **Source:** Discord engineering blog, *How Discord Stores Billions of Messages* (2017) and
  *How Discord Stores Trillions of Messages* (2023).

### InnoDB: clustered B+trees and the doublewrite buffer

- **Context:** MySQL's default engine: a table *is* a B+tree on the primary key (16 KB pages,
  rows in the leaves); secondary-index leaves store the primary key.
- **Problem:** a 16 KB page write can be torn by a power cut, and redo records assume a valid
  base page, so redo alone cannot repair it.
- **What they did:** redo log plus the **doublewrite buffer**: dirty pages are written to a
  doublewrite area and synced *before* the in-place write; recovery restores a torn page from
  its copy, then applies redo (section 9).
- **Trade-off / what it cost:** pages are written twice (the doublewrite part sequentially);
  random primary keys (UUIDv4) split leaves all over the index; secondary lookups descend twice.
- **Lesson for your interviews:** "Random UUID primary keys hurt clustered B-trees; prefer
  time-ordered IDs" ([`../partitioning/`](../partitioning/) covers Snowflake-style IDs).
- **Source:** MySQL Reference Manual, *Doublewrite Buffer* and *Clustered and Secondary Indexes*.

### Uber: write amplification moves a company from Postgres to MySQL

- **Context:** Uber's 2016 post on moving its core storage (the Schemaless layer) from
  PostgreSQL to MySQL.
- **Problem:** a PostgreSQL UPDATE writes a new tuple version and index entries point at
  physical tuple locations, so an update could need new entries in every index (unless the
  heap-only-tuple optimization applies), all WAL-logged, and the physical WAL shipped it all to
  replicas across data centers. The post also cites replica MVCC and upgrade pain.
- **What they did:** moved to MySQL/InnoDB, whose secondary indexes point at the primary key, so
  an update that does not touch indexed columns rewrites only the clustered row; logical
  row-based replication.
- **Trade-off / what it cost:** secondary lookups descend twice; the post was widely debated and
  the answer depends on index count and how often indexed columns change.
- **Lesson for your interviews:** "Physical vs logical row pointers in indexes decide the write
  amplification of updates: count your indexes before your QPS."
- **Source:** Evan Klitzke, *Why Uber Engineering Switched from Postgres to MySQL*, Uber
  Engineering blog, 2016.

### Amazon Aurora: the log is the database

- **Context:** AWS's MySQL- and PostgreSQL-compatible database on storage spread across
  availability zones.
- **Problem:** a classic engine on networked storage turns each write into many network I/Os
  (redo, pages, doublewrite, binlog), mirrored again for replication.
- **What they did:** the database sends only **redo log records** to storage; storage is split into
  10 GB segments replicated 6 ways across 3 AZs (write quorum 4/6, read quorum 3/6: 4 + 3 is more
  than 6, so every read set shares at least one node with every write set); storage nodes apply the
  log to materialize pages in the background, so the database writes no pages, does no checkpoints and does
  not replay the log before serving after a crash.
- **Trade-off / what it cost:** a purpose-built storage service, one writer per cluster, platform
  lock-in.
- **Lesson for your interviews:** "If the WAL is durable and replicated, pages are a cache you
  can rebuild" (section 5 plus the quorums of [`../replication/`](../replication/)).
- **Source:** Verbitski et al., *Amazon Aurora: Design Considerations for High Throughput
  Cloud-Native Relational Databases*, SIGMOD 2017.

### Basho Riak: Bitcask as the default backend

- **Context:** Riak, a Dynamo-style key-value store, shipped Bitcask as its default per-node engine.
- **Problem:** predictable low latency, high write throughput, trivial crash recovery.
- **What they did:** section 4 exactly: append-only files with CRCs, an in-memory keydir, merge
  with hint files.
- **Trade-off / what it cost:** all keys in RAM, no ordered scans; Riak also offered a LevelDB
  backend for larger keyspaces and for its secondary indexes.
- **Lesson for your interviews:** "Log plus hash index is the simplest fast engine; do the keydir
  RAM math first."
- **Source:** Sheehy & Smith, *Bitcask: A Log-Structured Hash Table for Fast Key/Value Data*,
  Basho, 2010.

### PostgreSQL "fsyncgate" (2018): when fsync does not mean what you think

- **Context:** PostgreSQL writes data files through the page cache and fsyncs them at each
  checkpoint, after which the WAL that could rebuild them may be recycled.
- **Problem:** in 2018 developers found that on Linux, after a failed writeback, `fsync` reports
  the error once and the kernel may then treat the pages as clean. PostgreSQL retried at the next
  checkpoint, the retry "succeeded", the checkpoint completed while the data had never reached
  disk: silent data loss without a bug in PostgreSQL's own logic.
- **What they did:** PANIC on fsync failure and recover from the WAL instead of retrying (minor
  releases in early 2019, with a `data_sync_retry` setting). Later research found many storage
  systems mishandling fsync errors.
- **Trade-off / what it cost:** a crash-restart on storage errors instead of limping on.
- **Lesson for your interviews:** "On any fsync failure, crash and recover from the log; never
  retry and continue."
- **Source:** Jonathan Corbet, *PostgreSQL's fsync() surprise*, LWN.net, 2018; PostgreSQL
  release notes, 2019; Rebello et al., *Can Applications Recover from fsync Failures?*, USENIX
  ATC 2020.

## 16. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing an engine | names LSM vs B-tree and their textbook trade-off | maps the workload's read/write/scan mix and key distribution to R, U, M with numbers | asks what the data will look like in 3 years and which cost will dominate the bill then |
| Durability | "we fsync the WAL" | group commit, torn pages, directory fsync, replication vs local fsync | defines the durability contract per data class and proves it with fault injection in CI |
| Capacity and cost | sizes disk for the data | adds space amp, replication and compaction headroom; checks SSD endurance | turns R/U/M into \$ per month and per request and picks the knob with the best \$ return |
| Operability | knows compaction exists | alerts on compaction debt, L0 count, stalls, tombstone scans, bloat | designs so a node can be rebuilt fast (bulk-load SSTables, snapshots) and failure stays local |
| Migration | swaps the engine and hopes | shadow writes, dual reads, data diffs, staged cut-over | owns a migration plan with exit criteria and rollback, like MyRocks' and Discord's |

- **Space amplification is a line item.** 100 TB of logical data × 3 replicas at space amp 2.0
  instead of 1.1 is $300 \times 0.9 = 270$ TB extra; at \$0.08 per GB-month of block storage
  that is about \$21,600 per month. Compaction policy is a finance decision.
- **Write amplification wears out flash.** 50 MB/s of user writes × WA 20 = 1 GB/s of device
  writes = 86 TB per day. A drive rated at 1 drive-write-per-day of 7.68 TB absorbs 7.68 TB/day,
  so endurance alone needs ~12 such drives, before capacity. Lower WA (tiered, larger memtables,
  key-value separation) can cut SSD spend more than any capacity optimization.
- **The engine shapes the API.** Tombstones make deletes expensive later; random UUID keys make
  B-tree inserts expensive now; unbounded per-key histories make LSM reads expensive forever.
  Push back on product requirements that fight the engine, or pick a different engine.
- **Tail latency comes from background work.** Compaction, checkpoints, vacuum and GC are where
  p99.9 spikes come from. Budget I/O for them (rate limits), and test at the data size and age you
  will have in a year, not on a fresh empty node.
- **Rebuild time is availability.** A node with 10 TB that re-replicates at 200 MB/s takes ~14
  hours; ingesting pre-built SSTables or snapshots instead of replaying writes is what makes
  replacing nodes routine (see [`../replication/`](../replication/)).
- **Recovery time is a policy, not a property.** Crash-recovery RTO ≈ redo since min recLSN
  (checkpoint interval × WAL rate ÷ replay rate) + undo of the longest loser (section 13). Bound
  both (page cleaning, transaction size limits) or make crash recovery irrelevant by failing over
  to a replica; then the engine's recovery time only decides how long you run with one copy fewer.
- **The question behind the question:** "Which database?" asks whether you can derive the answer
  from access patterns and costs, and know what will page you at 3 a.m.

## 17. Practical tips, debugging and common interview mistakes

- **"Reads got slower over a week"** (LSM): L0 file count, pending compaction bytes, tombstones
  scanned per read, bloom filters evicted from the block cache.
- **"p99 write latency spikes periodically"**: write stalls (compaction behind) or checkpoints
  flushing dirty pages; match the period to the flush/checkpoint interval.
- **Disk full during compaction**: tiered merges need free space equal to their inputs; alert on
  headroom, not only on usage. **B-tree bloat**: random keys, deletes without merges and MVCC
  versions; rebuild online, prevent with fill factor.
- **Measure**: RocksDB statistics and `db_bench`, InnoDB metrics, `iostat` (device writes /
  application writes = your write amplification), `fio` for raw device numbers.
- Mistakes that cost points: "Cassandra is faster" without saying for which operation; acking
  before fsync; sizing disks without compaction headroom; a column store on an OLTP path; bloom
  filters for range scans; "a B-tree lookup is `log2(N)` disk reads" (it is $\log_f N$ with $f$
  in the hundreds, upper levels cached).

## 18. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Define read, write and space amplification. What does the RUM conjecture say?
   <details><summary>Answer</summary>

   Read amp: disk reads per lookup. Write amp: device bytes / application bytes. Space amp: disk
   bytes / live bytes. RUM (Athanassoulis et al., 2016): optimize at most two of Read, Update,
   Memory. Section 10: Bitcask WA 2.2 but 38 reads per scan; leveled LSM space 1.4 but WA 16;
   B+tree scans in 1.5 reads but WA 35.

   **Follow-up:** Where does a B+tree's write amplification come from if an update writes only one
   page? — Page size ÷ record size for every page flushed (4 KB for a 51-byte update), plus the redo
   log, plus doublewrite or full-page images; it shrinks when several updates hit a page between
   checkpoints. Section 10 measured 34.7× with 4 KB pages and a checkpoint every 1,000 ops; 16 KB
   pages make it worse.

   </details>

2. [Senior] Why is random I/O so much more expensive than sequential on an HDD? On an SSD?
   <details><summary>Answer</summary>

   HDD: a seek plus half a rotation per random I/O (~5–10 ms), ~100–200 IOPS × 4 KB ≈ 0.5 MB/s
   versus 100–250 MB/s streaming, a 300–500× gap. SSD: no seek, so random reads are cheap, but
   flash erases in large blocks, so scattered small writes cause FTL garbage collection (device
   write amplification) and wear.

   **Follow-up:** NVMe random reads are cheap, so why do LSM-trees still matter on SSDs? — Because
   of writes: scattered in-place page updates make the FTL copy valid pages before erasing blocks
   (device write amplification) and burn endurance, while large sequential files that die together
   keep device WA near 1. LSMs also compress better and reach lower space amplification, which on
   flash is money.

   </details>

3. [Senior] What does `fsync` guarantee, and what three mistakes do engines make around it?
   <details><summary>Answer</summary>

   Data and metadata of that file reach stable storage before it returns. Mistakes: acking before
   fsync; not fsyncing the directory after creating/renaming a file (it can vanish, see
   `disk.cpp`); retrying a failed fsync and continuing (Linux may have dropped the dirty pages:
   PostgreSQL's fsyncgate; crash and replay the log instead).

   **Follow-up:** Your database runs on a replicated cloud block volume; does fsync now mean the
   data survives anything? — It means it survives the volume's failure model (replication inside one
   zone), not the loss of the zone, an operator deleting the volume or a bug writing garbage.
   Cross-zone durability needs replication above the volume, and point-in-time recovery needs
   backups plus archived WAL.

   </details>

4. [Senior] How does Bitcask work, and when would you not use it?
   <details><summary>Answer</summary>

   Append-only files + in-memory keydir (key → file, offset, size, seq): 1 read per get, 0 for
   absent keys; merge with hint files reclaims space. Not when keys exceed RAM (~50–60 GB per
   billion 20-byte keys), when you need range scans, or when restart time per key matters.

   **Follow-up:** Keys grow to 3× RAM; what is the smallest change that keeps Bitcask working? —
   Shard across more nodes so each keydir fits, or shrink entries (hash the key to 8 bytes and
   verify on read). Moving the keydir to disk as sorted files is reinventing the LSM-tree; at that
   point use one.

   </details>

5. [Senior] What is a write-ahead log and how does recovery use it?
   <details><summary>Answer</summary>

   Append and fsync a description of each change before applying or acknowledging it. Recovery
   loads the last consistent state (checkpoint or MANIFEST) and replays newer log records up to
   the first bad CRC/length. `lsm.hpp` then flushes the replayed memtable and starts a fresh WAL.

   **Follow-up:** Why must recovery never append new records after a torn tail? — The next replay
   stops at the first bad CRC and silently drops every acknowledged record after the garbage.
   Truncate to the last valid record (or start a fresh WAL, as `lsm.hpp` does) before accepting
   writes; exercise 2 makes exactly this bug.

   </details>

6. [Staff] What is a torn write? How do you detect and repair one?
   <details><summary>Answer</summary>

   A write bigger than the device's atomic unit, partly applied by a crash. Detect with
   checksums per record or page. Repair: for logs, cut the tail and never append after it; for
   in-place pages, keep a second copy (InnoDB doublewrite) or a full page image in the WAL
   (PostgreSQL `full_page_writes`).

   **Follow-up:** Your device guarantees atomic 4 KB writes but pages are 16 KB; options? — Keep
   torn-page protection (doublewrite or full-page images after each checkpoint), use 4 KB pages
   (lower fan-out, more pages), or rely on a copy-on-write file system or device that guarantees
   page-sized atomic writes, in which case the doublewrite can be disabled. Verify the guarantee
   with power-cut tests, not the datasheet.

   </details>

7. [Staff] Explain group commit and estimate its effect with a 1 ms fsync.
   <details><summary>Answer</summary>

   Concurrent committers wait for one shared fsync. One commit per fsync caps at ~1,000/s; 50
   per fsync gives ~50,000/s with no loss, at up to one fsync of extra latency. Periodic fsync
   (Redis `everysec`, `every:N`) acks before the fsync and loses acked writes (1.1–12.8 per crash
   in the durability figure).

   **Follow-up:** After adding group commit with a fixed 2 ms wait, throughput is fine but p99
   commit latency rose at night. Why? — At low concurrency each commit waits the full timer for
   companions that never come. Batch adaptively instead: whoever arrives while an fsync is in flight
   joins the next one, so a lone commit pays one fsync and a crowd shares it.

   </details>

8. [Senior] Walk through the write and read paths of an LSM-tree.
   <details><summary>Answer</summary>

   Write: WAL append (+ fsync policy), sorted memtable; when full, freeze it, new WAL, write an
   L0 SSTable, swap the MANIFEST, delete the old WAL; compaction merges downward. Read: memtable,
   immutable memtable, L0 newest first, one file per deeper level; per file: key range → bloom →
   sparse index → one block; stop at the first hit (a tombstone means deleted).

   **Follow-up:** What happens to writes while a memtable is being flushed, and when do they stop? —
   A new memtable and WAL take writes immediately; the frozen one flushes in the background. If
   immutable memtables or L0 files pile up faster than flush and compaction drain them, the engine
   slows and then stops writes (RocksDB's write stalls).

   </details>

9. [Staff] Leveled vs size-tiered compaction?
    <details><summary>Answer</summary>

    Leveled: one non-overlapping sorted run per level, levels ~10× apart; WA ~10–30, space ~1.1,
    few files per read. Tiered: merge T similar-size runs; WA ≈ number of tiers (6.7 vs 15.8
    measured), space up to ~2×, more runs per read. Leveled for read/space, tiered for writes,
    time-window for TTL'd time series.

    **Follow-up:** 90% of writes are time series with a 30-day TTL; which compaction? — Time-window
    compaction: compact only inside a time bucket and drop whole expired files, so write
    amplification approaches the tiered cost and deletes cost nothing. Leveled would rewrite each
    point ~15 times before it expires; out-of-order writes into old windows are the thing to watch.

    </details>

10. [Staff] Estimate leveled write amplification for fan-out 10 and 4 levels.
    <details><summary>Answer</summary>

    WAL 1 + flush 1 + 3 level moves × (f/2 to f) = 3 × (5 to 10): total ~17–32. Measured 14.5–15.8
    with 3–4 levels. A smaller fan-out (4) gives more but cheaper levels: 13.3 measured.

    **Follow-up:** How would you halve leveled write amplification without changing engines? —
    Bigger memtables and L1 (fewer levels), a tiered upper part with leveled bottom (hybrid),
    key-value separation for large values (WiscKey, RocksDB BlobDB), or a lower fan-out where space
    allows. Each moves cost to reads or space; measure device bytes per user byte before and after.

    </details>

11. [Senior] When can a tombstone be dropped? What is `gc_grace_seconds` for?
    <details><summary>Answer</summary>

    Only when no older file below can hold the key; otherwise the old value resurrects (our
    negative control brought back 230 deleted keys). In replicated Cassandra, also only after
    repair has had time to copy the tombstone to replicas that missed the delete:
    `gc_grace_seconds`, 10 days by default.

    **Follow-up:** Repairs run every 15 days but `gc_grace_seconds` is 10 days; what goes wrong? — A
    replica that missed a delete still has the value after the other replicas have purged their
    tombstones; the next repair copies the value back and the deleted data resurrects. Repair must
    complete within `gc_grace_seconds`, or the window must grow.

    </details>

12. [Staff] How does an LSM-tree give a reader a consistent snapshot without locks, and what does
    holding one for a day cost?
    <details><summary>Answer</summary>

    Every write gets an increasing sequence number and internal keys are `(key, seq)`; a snapshot is
    just a number $S$ and a read returns the newest version with seq ≤ $S$. Compaction keeps the
    newest version per key in each stripe between open snapshots and drops tombstones only at the
    bottom (`lsm_snapshots.hpp`; 712 versions kept = brute force, and ignoring snapshots returned
    17,970 wrong reads). Cost: each open snapshot pins up to one extra version of every key
    overwritten after it (1,000 → 2,000 versions for 1,000 keys), so a day-long snapshot under heavy
    overwrites can double space and slow scans, just like a long transaction pins PostgreSQL's
    vacuum horizon.

    **Follow-up:** The nightly backup needs a consistent copy of 2 TB and takes 6 hours; how do you
    avoid pinning versions? — Take a checkpoint instead: hard-link the immutable SSTables and copy
    the MANIFEST and the WAL tail. Compaction keeps running; the backup only delays deleting
    replaced files, so budget disk headroom equal to 6 hours of compaction churn, or back up from a
    replica.

    </details>

13. [Senior] Derive the bloom filter FPR and optimal k. Bits per key for 1%?
    <details><summary>Answer</summary>

    A bit stays 0 with probability $x = e^{-kn/m}$, so FPR $= (1-x)^k$ and
    $\ln \text{FPR} = -\frac{m}{n} \ln x \cdot \ln(1-x)$. This is the same for $x$ and $1-x$ and has only one
    lowest point, so the minimum is at $x = \frac{1}{2}$ (half the bits set): $k = (m/n)\ln 2$, giving $0.6185^{m/n}$.
    For 1%: $m/n = \ln 100 / \ln(1/0.6185) \approx 9.6$ bits, k = 7. Measured 0.84% at 10 bits.

    **Follow-up:** Filters take 1.25 GB per node and you may only spend 0.6 GB; where do you take
    the bits from? — From the last level, which holds ~90% of the keys: Monkey-style allocation
    gives the small upper levels more bits per key and the bottom fewer. If most gets are for keys
    that exist, drop the bottom-level filters entirely: the last level's own filter only helps absent
    keys. Keep the others: they let a get of a present key skip the newer levels (section 8).

    </details>

14. [Staff] RAM for the filters and index of a 1-billion-key LSM-tree with 100-byte records?
    <details><summary>Answer</summary>

    Bloom at 10 bits/key: 1.25 GB. Index: 100 GB / 4 KB = 25M blocks × ~30 B = 0.75 GB. ~2 GB per
    node, versus 50+ GB for a Bitcask keydir of the same keys.

    **Follow-up:** Latency spikes when filter and index blocks fall out of the block cache; fix? —
    Pin L0 and top-level filters and indexes, cache them at high priority, or partition them so only
    the needed piece is loaded; size the cache for the metadata first. A filter that has to be read
    from disk costs the I/O it was meant to save.

    </details>

15. [Senior] Height of a B+tree for 1 billion keys with 16 KB pages?
    <details><summary>Answer</summary>

    Fan-out ~500–1,000. With 100 keys per leaf: $10^7$ leaves, $\lceil \log_{500} 10^7 \rceil = 3$
    internal levels, height 4. Internal pages ≈ 20,000 × 16 KB = 320 MB: cache them and a lookup
    is one I/O.

    **Follow-up:** Keys are 200-byte strings; what changes? — Fan-out drops to ~16 KB / 200 B ≈ 80,
    so a billion keys need about 5 levels instead of 4 and internal levels grow. Prefix compression
    and suffix truncation of separators (store the shortest string that separates two children)
    restore most of the fan-out.

    </details>

16. [Senior] Why are B+tree leaves ~69% full after random inserts? What do you do about it?
    <details><summary>Answer</summary>

    Pages are half full after a split and fill until the next. In a growing tree there are always more
    young pages than old ones, so the average is below 75%: it is $\ln 2 \approx 0.693$ (section 9; Yao
    1978; 69.3% measured). Bulk-load sorted data (3,226 vs 4,704 pages), split the rightmost
    page unevenly for append-mostly keys, use a fill factor < 100% if rows grow in place.

    **Follow-up:** Why do engines leave free space in table pages too (PostgreSQL's table
    `fillfactor`)? — So an updated row version fits on the same page: PostgreSQL's HOT updates then
    need no new index entries. The default is 100 for tables (append-mostly), and 90 for B-tree
    indexes; lower it for update-heavy tables.

    </details>

17. [Staff] Why does InnoDB need a doublewrite buffer if it has a redo log?
    <details><summary>Answer</summary>

    Redo records modify a page and assume the base page is intact; a torn 16 KB page is neither
    old nor new. The doublewrite copy, synced before the in-place write, restores the page, then
    redo applies. PostgreSQL logs full page images instead.

    **Follow-up:** The power cut tears a page *inside the doublewrite area*; is that page lost? —
    No: the in-place write starts only after the doublewrite batch is synced, so if the doublewrite
    copy is torn (its checksum fails) the home page was never touched and is still the old,
    intact version; recovery uses it and redo brings it forward. Exactly one of the two copies can
    be torn at any time, which is the whole trick; it is also why the doublewrite area may be
    disabled on storage with atomic page-sized writes, and why its cost is one sequential batch,
    not extra seeks.

    </details>

18. [Staff] How does LMDB commit without a WAL, and what does it cost?
    <details><summary>Answer</summary>

    Copy-on-write: copy the leaf and every ancestor, then atomically publish the new root; a crash
    leaves the old root valid and readers use old roots as lock-free snapshots. Cost: `height`
    pages per update (3.02 vs 1.05 in place), WA 286× for one-update transactions vs 34× with
    1,000 per transaction, a single writer, free-page tracking.

    **Follow-up:** Why does LMDB allow one writer, and what happens if a reader holds a transaction
    open for hours? — Two concurrent copy-on-write writers would produce two new roots that cannot
    be merged without locking. A long reader pins its root, so pages freed since then cannot be
    reused and the file grows until the reader finishes: the same pinning as snapshots in LSMs and
    MVCC horizons.

    </details>

19. [Staff] A B+tree engine uses STEAL and NO-FORCE. Why does that require both undo and redo, and
    what do compensation log records add?
    <details><summary>Answer</summary>

    STEAL lets the pool write a page holding uncommitted changes, so disk can contain losers' changes:
    undo. NO-FORCE acknowledges a commit after one log flush, so disk can lack winners' changes:
    redo. ARIES (section 13): analysis from the last fuzzy checkpoint rebuilds the transaction and
    dirty-page tables; redo repeats history from the smallest recLSN, skipping changes whose pageLSN
    shows they are on the page; undo rolls losers back largest-LSN-first, one CLR per undone change,
    whose undoNextLSN points past it so a crash during undo never undoes twice. `recovery_check.cpp`:
    0 wrong after 1,500 crashes plus 705 inside recovery; removing undo, redo, the pageLSN test,
    CLRs or the WAL rule breaks 61.5–99.5% of trials.

    **Follow-up:** Recovery after a crash took 40 minutes; where did the time go and what do you
    change? — Either redo (min recLSN far back: rare checkpoints, hot pages never cleaned, a high
    WAL rate) or undo (a loser that ran for a long time; MySQL warns that rollback can take three or
    four times as long as the transaction ran). Clean pages in the background and checkpoint by WAL
    volume, cap transaction size, and put a replica in front so RTO is a failover; SQL Server's
    Accelerated Database Recovery makes undo near-instant with a persistent version store.

    </details>

20. [Staff] Loser T1's insert split a B+tree leaf, and committed T2 then inserted into the new
    page. How does ARIES roll T1 back without destroying T2's key?
    <details><summary>Answer</summary>

    It must not undo the split page by page: rebuilding the old leaf would orphan T2's committed
    key. ARIES/IM runs the split (a structure modification) as a **nested top action**: ordinary
    log records, then a dummy CLR whose undoNextLSN points to T1's record from before the split, so
    rollback skips the split and the tree keeps its new shape (valid, just with one more page). T1's
    insert is undone **logically**: "delete key K", re-traversing the tree to wherever K now lives,
    with a CLR for the page actually changed. Redo stays page-oriented, so repeating history still
    needs no tree traversal (section 13; splits in section 9).

    **Follow-up:** The crash hits halfway through the split, before the dummy CLR is written. What
    does recovery do, and why can no committed transaction have used the half-split pages? — Redo
    repeats the partial split; undo sees ordinary undoable records (no dummy CLR yet) and reverses
    them page by page, restoring the pre-split tree, then logically undoes T1's earlier work. That
    is safe only because an unfinished SMO is isolated: ARIES/IM serializes SMOs with a tree latch
    and marks pages under modification, so other transactions wait rather than insert into a page
    whose split may still be undone. InnoDB gets the same guarantee because a split lives inside
    one mini-transaction, whose redo is applied all-or-nothing.

    </details>

21. [Staff] PostgreSQL's WAL is redo-only. How does it survive STEAL without an undo pass, and what
    does that cost?
    <details><summary>Answer</summary>

    An update never overwrites a tuple in place: it writes a new version stamped with the
    transaction id. A version is visible only if its creating transaction is marked committed in
    `pg_xact`, and a transaction interrupted by a crash never is, so its versions on disk (stolen
    pages) are simply invisible; recovery replays the WAL from the last checkpoint's REDO point and
    is done. The cost moved into MVCC: dead versions, index entries per version unless the update is
    HOT, `VACUUM`, bloat and transaction-id wraparound ([`../databases/`](../databases/) section 8),
    and checkpoints that write every dirty buffer.

    **Follow-up:** A transaction had inserted 50 GB when the server crashed; what happens at restart
    and afterwards? — Restart needs no rollback, so it is as fast as redo; but the 50 GB of dead
    tuples stay in the heap and indexes until vacuum processes them, scans read them meanwhile, and
    the files do not shrink without a rewrite (`VACUUM FULL`, pg_repack). InnoDB would instead spend
    a long time rolling the insert back.

    </details>

22. [Staff] LSM or B+tree for (a) 1M metric points/s, (b) a ledger with range queries per account,
    (c) "was this URL crawled?" over 10 billion keys?
    <details><summary>Answer</summary>

    (a) LSM-like TSDB, time-partitioned blocks, Gorilla encoding, retention by dropping files.
    (b) B+tree RDBMS: transactions, range scans, steady latency, modest write volume. (c) LSM with
    bloom filters (absent keys cost ~0.01–0.05 reads) or a sharded bloom filter in front
    ([`../probabilistic/`](../probabilistic/)).

    **Follow-up:** For (c) the service must also return when the URL was crawled; do bloom filters
    still help? — Yes. An absent key still costs almost nothing. A present key needs one read, the one
    that finds it, and the filters save the reads of the newer files that do not hold it (1.04 blocks
    per get instead of 4.08 on our leveled tree, section 8). Size the cache for the present-key reads.

    </details>

23. [Senior] Why do column stores scan 10× fewer bytes, and why are they bad at OLTP?
    <details><summary>Answer</summary>

    Only the queried columns are read (4.0 of 9.6 MB) and single-typed columns encode well
    (0.93 MB); zone maps skip row groups. A single-row read or write touches every column file
    and breaks encodings, so writes are buffered in a row-oriented delta store.

    **Follow-up:** The column store ingests 200,000 single-row inserts per second and queries slow
    down; why? — Every insert creates a tiny part or delta that background merges must fold in; when
    they fall behind, queries open thousands of small parts (ClickHouse rejects inserts with "too
    many parts"). Batch thousands of rows per insert or buffer them first: the write-optimized delta
    store of section 11, an LSM-tree again.

    </details>

24. [Staff] p99 reads on Cassandra doubled over a month, traffic unchanged. What do you check?
    <details><summary>Answer</summary>

    Tombstones scanned per read (deletes, TTLs, queue-like use), SSTables per read and pending
    compactions, partition sizes (hot/wide), GC pauses, bloom false-positive ratio, disk
    utilization. Fixes: compaction strategy (TWCS for TTL data), partitions that bound
    tombstones, shorter `gc_grace_seconds` if repairs allow, capacity.

    **Follow-up:** The cause is a queue-like table with millions of tombstones per partition;
    redesign? — Bucket the partition key by time so readers start in a bucket after the deleted
    range, use time-window compaction so whole files expire, or take the queue out of Cassandra (a
    log such as Kafka or a purpose-built queue).

    </details>

25. [Staff] A team switches MySQL primary keys from auto-increment to UUIDv4. What happens?
    <details><summary>Answer</summary>

    Rows are clustered by primary key, so inserts hit random leaves: more splits, ~69% fill, every
    leaf hot for writes, more dirty pages per checkpoint, and every secondary index carries the
    16-byte key. Use time-ordered IDs (UUIDv7, Snowflake).

    **Follow-up:** The external API must keep exposing random UUIDs; now what? — Keep a compact,
    time-ordered internal primary key (bigint or UUIDv7) for clustering and store the random UUID in
    a unique secondary index used only for lookups; joins and foreign keys use the internal key.

    </details>

26. [Principal] A 300 TB replicated LSM cluster dominates your storage bill. Where do you look?
    <details><summary>Answer</summary>

    Space amp by level and table (obsolete versions, tombstones, tiered duplicates), compression
    per level (strong on the bottom ~90%), TTLs and whether expired data is dropped as whole
    files, replication factor per data class, large values that belong in object storage. Price
    each lever in \$/month and test on a subset of nodes.

    **Follow-up:** Finance wants 30% off in one quarter with no SLO risk; which two levers first,
    and how do you prove the risk is low? — Stronger compression on the bottom level and enforcing
    TTLs (drop whole expired files) usually give the most for the least risk; then
    space-amplification tuning. Roll out per data class on a canary set of nodes, compare p99, CPU
    and compaction debt against controls for two weeks, and keep a one-command rollback.

    </details>

27. [Principal] A product wants analytics on data at most 10 seconds old, over the OLTP database.
    HTAP or CDC into a warehouse?
    <details><summary>Answer</summary>

    Start from freshness, query shapes, sources and blast radius. HTAP (TiFlash learner replicas,
    AlloyDB or Oracle in-memory column copies) gives consistent, seconds-fresh analytics with no
    pipeline, but shares the database's failure domain, costs a second copy and couples analytics to
    one optimizer. CDC into a real-time column store or lakehouse isolates the blast radius and
    joins other sources, at seconds-to-minutes of lag and a pipeline to own. HTAP when the analytics
    are over this database and seconds matter; CDC for many sources, heavy ad-hoc scans or strict
    OLTP isolation.

    **Follow-up:** Six months later, ad-hoc scans on the columnar replicas make OLTP p99 rise; how,
    if they are separate machines? — Learners still consume the leader's replication bandwidth and
    lagging learners make the leader keep or snapshot more log; the optimizer may also start sending
    some OLTP-ish queries to columnar paths. Fix with resource groups and quotas, a separate cluster
    for ad-hoc work, or moving ad-hoc analysis to the warehouse.

    </details>

28. [Principal] An OLTP database must be serving again within 30 seconds of a host crash. What sets
    crash-recovery time, and what would you build?
    <details><summary>Answer</summary>

    Crash recovery = redo (WAL since min recLSN ÷ replay rate, plus page reads), plus undo of losers
    (zero in PostgreSQL, proportional to the longest transaction in InnoDB), plus startup.
    Checkpoints sized by WAL volume, page cleaning and transaction limits bound it, but at multi-TB
    scale and high write rates 30 s is fragile. Fail over instead: a synchronous or semi-synchronous
    standby with automated promotion (RTO = detection + promotion), or storage that applies redo
    itself (Aurora). Cost: a second machine and, for zero data loss, a cross-zone round trip per
    commit.

    **Follow-up:** Failover takes 25 s, but replication was asynchronous; what is your RPO, and how
    do you make it zero? — RPO equals the replication lag at the crash: acknowledged commits the
    standby never received are lost. For zero, acknowledge commits only after at least one standby
    (or a storage quorum) has the WAL durably, and fence the old primary with an epoch so it cannot
    accept writes after it comes back.

    </details>

29. [Principal] A team proposes writing its own storage engine for a new product. When do you say
    yes?
    <details><summary>Answer</summary>

    Almost never: the cost is not the data structure but correctness under crashes (fsync semantics,
    torn writes, recovery that survives crashes during recovery, as this module's checks show),
    compaction or vacuum tuning, tooling and years of operational learning. Reuse a proven engine
    (RocksDB, SQLite, a managed database) and spend the effort on the data model. Say yes only when
    a large, stable, unusual workload gains 2–10× in cost or latency for years (Kafka's log,
    Gorilla-style time-series blocks), with fault injection from day one and an exit path.

    **Follow-up:** They show RocksDB's ~15× write amplification is unaffordable at 1 GB/s of ingest;
    now what? — Tune before building: tiered or universal compaction, larger memtables,
    time-partitioned column families with whole-file TTL drops, and key-value separation (BlobDB)
    for large values; measure device bytes per user byte after each change. Only if the gap remains
    above ~2× does a purpose-built log-structured design earn a proposal, scoped to that workload.

    </details>

30. [Principal] How do you migrate production from one storage engine to another with no downtime?
    <details><summary>Answer</summary>

    Replicate or dual-write into the new engine (CDC), bulk-load history, verify with continuous
    data diffs and shadow reads (results and latency), cut reads over per shard with rollback,
    then retire the old writes. Set exit criteria (p99, space, CPU, errors) first; MyRocks and
    Discord's ScyllaDB migrations followed this shape.

    **Follow-up:** Halfway through, the continuous diff shows 0.01% mismatches nobody can explain;
    do you continue? — No: classify them first (clock or timestamp precision, last-writer-wins races
    between the two writes, encoding differences, real bugs), fix the source or the diff, and set an
    explicit mismatch budget per data class: zero for money and permissions, small and explained for
    derived data. Unexplained differences are where data loss hides.

    </details>

## 19. Exercises

1. **Break it (fsync).** In `lsm.hpp` `write_sstable`, delete `disk.fsync(name);`. Predict which
   `storage_check.cpp` lines fail and how recovery reacts. Why does the directory sync in
   `_commit_manifest` not save you?
   <details><summary>Observed</summary>

   Sections 1–3 pass, then the check dies at the first trial of section 4 with an uncaught
   exception, `sst-000011.sst: bad footer`, thrown by `open_sstable` inside `_recover`: no section-4
   line (or any later one) is printed and the run exits non-zero. The manifest named an SSTable
   whose bytes were still in the page cache at the power cut. The directory sync makes the
   *name* durable, not the file's contents; a real engine would refuse to start the same way.

   </details>
2. **Break it (torn tail).** In `LSMTree::_recover`, replace the final `flush()` with code that
   keeps appending to the newest replayed WAL. Predict how many of the 120 crash recoveries go
   wrong, which acknowledged writes are lost, and why only after a *second* crash.
   <details><summary>Observed</summary>

   (Change tried: point `wal_name` at the newest replayed WAL instead of flushing.) Two
   lines fail: "fsync every write: recover == all acked writes" (3 of 120 crashes wrong) and
   "periodic fsync every 8 writes" (2 of 120 wrong); the torn-tail line still passes. Each trial
   crashes twice: writes acknowledged after the first recovery were appended *behind* a torn or
   garbage tail, so the second replay stops at the bad CRC and drops them.

   </details>
3. **Break it (separator).** In `BPlusTree::_split_leaf`, return `left.keys.back()` instead of
   `right.keys[0]`. Predict which checks fail. Why do gets for keys equal to the separator descend
   into the wrong leaf?
   <details><summary>Observed</summary>

   The four "== dict, invariants every 400 ops" lines fail (orders 3/4/5/32: 413, 279, 254 and
   252 mismatches; 7,011, 4,021, 2,962 and 1,013 invariant violations). The fill-factor, height,
   bulk-load and no-rebalance lines still pass: they never look a key up through a split. The
   separator must be the smallest key of the right page, because a key equal to a separator is
   routed right. With `left.keys.back()` that key is still in the left page, so gets miss it.

   </details>
4. **Break it (recLSN).** In `ARIES::recover`'s analysis loop, replace
   `crash_dpt.try_emplace(rec.page, lsn)` with `crash_dpt[rec.page] = lsn`. Predict which
   `recovery_check.cpp` lines fail and why the *first* LSN matters.
   <details><summary>Observed</summary>

   Four lines fail: the scenario's "redo from min recLSN ..." (redo starts at LSN 8 instead of 2, 2
   redone and 1 skipped instead of 3 and 3; in this small history every skipped change was already
   on disk, so "recovered == T1's writes only" still passes by luck); both random-crash lines
   ("recovered == committed writes": 1,093 crashes, 293 of 500 trials wrong; "crashes during
   recovery are recovered from too": the same 293 of 500); and "physical before/after images: even
   redo WITHOUT the pageLSN test" (512 crashes, 72 of 200 trials wrong): idempotent images do not
   help when redo never *visits* the change. recLSN must be the first LSN that dirtied the page
   since it was last written; a later one makes redo skip committed changes that existed only in the
   lost pool.

   </details>
5. **Monkey.** Give each LSM level its own bloom bits per key (same total memory as 10 bits/key,
   more on small levels) and beat the uniform allocation on absent-key I/O. *Success:* on
   `compare.hpp`'s leveled tree (runs of 70, 70, 202, 2,569 and 20,000 keys) uniform 10 bits/key
   measures 0.050 blocks per absent get (0.041 predicted, 5 runs × 0.0082); the optimal allocation
   (rates proportional to the level sizes, section 8: ~21, 21, 19, 14 and 9.4 bits/key) predicts
   0.013, ~3.2× fewer. Reach ≤ 0.025 measured over 5,000 absent keys with total filter bits within 1%
   of uniform.
6. **Block cache.** Add an LRU block cache to `LSMTree`; with Zipf-distributed gets (the $i$-th most
   popular key has weight $1/i^{0.99}$; popular keys are spread at random over the key space), plot
   reads per get vs cache size, and check that cached reads return the same values. *Success:* 0
   mismatches vs the model over 20,000 such gets on the same tree (2,383 blocks); reference
   block reads per get: 1.02 without a cache, 0.83 / 0.63 / 0.53 / 0.36 with 1% / 5% / 10% / 25%
   of the blocks cached (an offline LRU replay of the block trace). Match within ±0.03.
7. **Range tombstones.** Implement `delete_range(lo, hi)` as one record honoured by gets, scans
   and compaction; compare with a plain dictionary under random range deletes. *Success:* 0 mismatches
   over 10,000 ops with 2% range deletes (leveled and tiered); a 1,000-key range delete writes 1
   record, not 1,000; no range tombstone survives a compaction into the bottom level.
8. **Prefix compression.** Store block keys as (shared prefix length, suffix) with a full key
   every 16 entries (LevelDB's restart points); measure the saving on `user%07d` keys.
   *Success:* round-trip equality on every block, and key bytes (with their 2-byte lengths) down
   ~67% on every 7th `user%07d` key (371 KB → 122 KB with 1-byte varint lengths); point gets still
   read one block.
9. **Key-value separation (WiscKey).** Move values ≥ 256 bytes to a value log with its own
   garbage collection; measure write amplification for 1 KB values before and after. *Success:*
   for 3,000 keys loaded then overwritten 6,000 times with 1 KB values (64 KB memtable, 4 KB
   blocks), the reference is 8.35× today (7.34× without the WAL); with the value log as the WAL
   expect ~1.06× before GC, and ≤ 2.5× with GC at 50% garbage (each pass copies one live byte per
   byte reclaimed, so ~2 + 0.06); equal to a plain dictionary throughout.
10. **Time-window compaction.** Compact only within time buckets and delete whole files past a
   TTL; show compaction write amplification near 1 on a metrics-like workload. *Success:* 30,000
   time-ordered keys (40-byte values) cost 4.79× (leveled) and 5.39× (tiered) excluding the WAL
   today; reach ≤ 1.3× and show that expiring a bucket deletes files without rewriting any byte.
11. **Savepoints.** Add `savepoint(txn)` and `rollback_to(txn, sp)` to `aries.hpp` using the same
    CLR machinery (ARIES' partial rollbacks); extend `crash_test` so transactions sometimes roll
    back to a savepoint and continue, and keep 0 wrong under the existing crash counts.
    *Success:* "recovered == committed writes" still 0 wrong over ≥ 1,500 crashes with ≥ 20% of
    transactions using a partial rollback; each partial rollback writes exactly one CLR per undone
    update, and a crash during it never undoes a change twice (the CLR count never exceeds the
    number of updates).
12. **Design: the storage layer of a metrics system.** For
    [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md), write a
    one-page design doc with the [`../principal/`](../principal/) template: engine, encoding
    (bytes per point), block layout, retention, compaction, disk and RAM per node for 10 million
    active series at 10-second resolution.
    Success criteria:
    - ingest rate derived and stated (10 million series / 10 s = 1 million points/s), with
      bytes per point within 2× of Gorilla's ~1.37 and disk per day computed from it
      (reference: $10^6 \times 1.37 \times 86{,}400 \approx 118$ GB/day, ~3.5 TB per replica for
      30 days);
    - names the compaction and retention choice (time-window blocks, whole-file drops) and its
      write amplification;
    - RAM per node for indexes, head blocks and caches, with the arithmetic;
    - \$/month for disks and nodes for 30 days of retention, with the arithmetic;
    - blast radius of a lost node and its rebuild time at a stated bandwidth.
13. **Design: a chat message store with deletes.** Choose an engine and key design for a
    Discord-like history (latest 50 messages per channel, bulk moderator deletes); bound the
    tombstones a read can hit in the worst case.
    Success criteria:
    - partition key and clustering order serve "latest 50" with one partition read;
    - a worst-case tombstone bound per read, derived from the bucket size and the delete pattern
      (reference: Discord's buckets span 10 days; Cassandra warns at 1,000 tombstones per read and
      aborts it at 100,000 by default, so a bulk delete larger than that inside one bucket must
      become a partition-level or range tombstone);
    - names the trade-off between bucket size, partition count and read fan-out;
    - `gc_grace_seconds` (or equivalent) tied to the repair schedule (default 10 days: repair
      must complete more often than that);
    - a rollback plan for the key-design migration, and scores >= 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

## 20. Resources

- Martin Kleppmann, *Designing Data-Intensive Applications*, chapter 3 "Storage and Retrieval",
  O'Reilly, 2017. The best single overview; this module follows its arc.
- Alex Petrov, *Database Internals*, O'Reilly, 2019. B-tree variants, LSM-trees, recovery, in depth.
- O'Neil, Cheng, Gawlick & O'Neil, *The Log-Structured Merge-Tree (LSM-Tree)*, Acta Informatica, 1996.
- Chang et al., *Bigtable: A Distributed Storage System for Structured Data*, OSDI 2006.
- Bayer & McCreight, *Organization and Maintenance of Large Ordered Indexes*, Acta Informatica,
  1972; Douglas Comer, *The Ubiquitous B-Tree*, ACM Computing Surveys, 1979.
- Andrew Yao, *On Random 2–3 Trees*, Acta Informatica, 1978 (the $\ln 2$ fill factor).
- Burton Bloom, *Space/Time Trade-offs in Hash Coding with Allowable Errors*, CACM, 1970;
  Kirsch & Mitzenmacher, *Less Hashing, Same Performance: Building a Better Bloom Filter*, 2006.
- Athanassoulis et al., *Designing Access Methods: The RUM Conjecture*, EDBT 2016.
- Dayan, Athanassoulis & Idreos, *Monkey: Optimal Navigable Key-Value Store*, SIGMOD 2017.
- Dong et al., *Optimizing Space Amplification in RocksDB*, CIDR 2017; Matsunobu, Dong & Lee,
  *MyRocks*, VLDB 2020; the RocksDB wiki: <https://github.com/facebook/rocksdb/wiki>.
- Lu et al., *WiscKey: Separating Keys from Values in SSD-Conscious Storage*, FAST 2016.
- Mohan, Haderle, Lindsay, Pirahesh & Schwarz, *ARIES: A Transaction Recovery Method Supporting
  Fine-Granularity Locking and Partial Rollbacks Using Write-Ahead Logging*, ACM TODS, 1992;
  Härder & Reuter, *Principles of Transaction-Oriented Database Recovery*, ACM Computing Surveys,
  1983 (STEAL/FORCE); Mohan & Levine, *ARIES/IM: An Efficient and High Concurrency Index
  Management Method Using Write-Ahead Logging*, SIGMOD 1992 (nested top actions for B+tree
  splits); Antonopoulos et al., *Constant Time Recovery in Azure SQL Database*, VLDB
  2019; PostgreSQL documentation, *WAL Internals*:
  <https://www.postgresql.org/docs/current/wal-internals.html>.
- Huang et al., *TiDB: A Raft-based HTAP Database*, VLDB 2020.
- Bender et al., *An Introduction to Bε-trees and Write-Optimization*, USENIX ;login:, 2015.
- Sheehy & Smith, *Bitcask: A Log-Structured Hash Table for Fast Key/Value Data*, Basho, 2010.
- Verbitski et al., *Amazon Aurora: Design Considerations for High Throughput Cloud-Native
  Relational Databases*, SIGMOD 2017.
- Pillai et al., *All File Systems Are Not Created Equal: On the Complexity of Crafting
  Crash-Consistent Applications*, OSDI 2014; Rebello et al., *Can Applications Recover from
  fsync Failures?*, USENIX ATC 2020.
- Melnik et al., *Dremel: Interactive Analysis of Web-Scale Datasets*, VLDB 2010; Stonebraker et
  al., *C-Store: A Column-oriented DBMS*, VLDB 2005; Boncz, Zukowski & Nes, *MonetDB/X100:
  Hyper-Pipelining Query Execution*, CIDR 2005; Apache Parquet documentation:
  <https://parquet.apache.org/docs/>.
- Pelkonen et al., *Gorilla: A Fast, Scalable, In-Memory Time Series Database*, VLDB 2015.
- SQLite file format (a complete, readable B-tree on-disk format): <https://www.sqlite.org/fileformat.html>.
