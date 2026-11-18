# Storage engines: how a database turns `put(key, value)` into bytes that survive a power cut

Every database you will name in a design interview (Postgres, MySQL, Cassandra, DynamoDB,
RocksDB, Kafka, Prometheus, BigQuery) is, at the bottom, a *storage engine*: a few thousand
lines that decide how keys and values are laid out on disk, what happens when the power fails
halfway through a write, and how many disk reads a lookup costs. In this folder you build all
the classic designs from scratch: an append-only log with a hash index (Bitcask), an LSM-tree
with a write-ahead log, SSTables, bloom filters, leveled and tiered compaction and crash
recovery, a B+tree with splits, merges, a buffer pool and copy-on-write accounting, and a
column store with dictionary, RLE and delta encodings. A simulated disk that loses unsynced
bytes and tears the last write lets the check crash every engine hundreds of times and prove
that recovery is correct. No RocksDB, no SQLite, no Parquet library: you see every line.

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

## Files

| File | What it teaches |
|------|-----------------|
| `disk.py` | `RealDisk` (real files, real `fsync`) and `SimDisk` (in memory, with a power-cut model: unsynced bytes lost, torn and garbage tails, unsynced directory entries vanish; `arm_crash(n)` fails the n-th mutating operation). |
| `bloom.py` | `BloomFilter` (double hashing over one blake2b digest), `optimal_k`, `expected_fpr`, `measure_fpr`; a local copy of [`../probabilistic/`](../probabilistic/)'s filter. |
| `log_kv.py` | `SimplestDB` (scan the log on read) and `LogKV` (Bitcask): CRC + sequence number per record, tombstones, in-memory keydir, `merge()` with hint files, crash-safe recovery. |
| `lsm.py` | `LSMTree`: CRC-framed WAL with fsync policy (`always`, `every:N`, `never`), bisect memtable, SSTables (blocks + sparse index + bloom + footer), atomic `MANIFEST`, leveled and size-tiered compaction, tombstones, range scans, WAL replay, `Stats` for R/W/space amplification, `get_explained()`. |
| `btree.py` | `BPlusTree`: splits, borrow/merge deletes, leaf-linked range scans, `bulk_load`, LRU buffer pool (optionally pinning internal pages), page I/O counters, in-place vs copy-on-write write accounting, `check_invariants()`, `height_formula`. |
| `columnar.py` | Row vs column layout on 200k events; dictionary, bit-packing, RLE, delta + zig-zag varints, zone maps, a vectorized predicate. |
| `compare.py` | One workload on every engine: write amp, I/Os per get / absent get / 20-key scan, space amp (the RUM conjecture measured). ~18 s. |
| `storage_check.py` | 29 checks in ~6 s: engines vs a `dict`, 280 simulated power cuts, B+tree invariants, bloom FPR vs formula, encodings, and 4 negative controls that must fail. |
| `lsm_visual.py` | Terminal walkthrough of the real `LSMTree`: WAL → memtable → flush → compaction, a get walking the levels, a torn WAL tail recovered. |
| `make_figures.py` → `images/` | The 8 figures below, computed by running the code (~80–110 s). |

### Suggested order

1. Read sections 1–2 (the three costs and the hardware that sets them). Run
   `python storage_engines/disk.py` (instant) to see a file that was fsynced yet vanished.
2. Read sections 3–4 and run `python storage_engines/log_kv.py` (<1 s): a 2,000-write log
   that reads 52 KB per get, then Bitcask doing the same with one read.
3. Read section 5 (crash safety). Then run `python storage_engines/lsm_visual.py` and press
   Enter through the seven steps; it is the whole LSM-tree in two minutes.
4. Read sections 6–8 with `lsm.py` open next to you (WAL, memtable, `write_sstable`,
   `_merge_write`, `get_explained`). Run `python storage_engines/lsm.py` (~15 s).
5. Read section 9 and run `python storage_engines/btree.py` (~5 s): 200k inserts, a 69.3%
   fill factor that matches $\ln 2$, and the buffer pool turning 4 reads per get into 1.3.
6. Run `python storage_engines/storage_check.py` (~6 s): every claim so far, checked.
7. Read section 10 and run `python storage_engines/compare.py` (~18 s): one table that
   explains when to pick which engine.
8. Read sections 11–13 and run `python storage_engines/columnar.py` (~2 s).
9. Read the case studies (14), the principal lens (15) and the tips (16); then answer the
   interview questions (17) out loud and do the exercises (18).

To redraw the pictures: `python storage_engines/make_figures.py`. Real files (the RealDisk
demos and the check) go to `storage_engines/out/` (gitignored) and are deleted afterwards.

---

## 1. What a storage engine does, and the three costs

A storage engine implements a tiny interface: `put(k, v)`, `get(k)`, `delete(k)`,
`scan(lo, hi)`, plus the promise that anything acknowledged survives a crash. Everything above
it (SQL, transactions, replication) is built on that interface. The engine has to answer three
questions, and each answer has a cost you can measure:

| Cost | Definition | Measured here as | Why you care |
|---|---|---|---|
| **Read amplification** (R) | work per lookup / the data actually wanted | disk reads per `get` / per range scan | p99 latency, IOPS budget |
| **Write amplification** (U, for *update*) | bytes written to the device / bytes the application wrote | `Stats.write_amp()`, device bytes / user bytes | throughput ceiling, SSD wear, cloud I/O bill |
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
   `fsync` of its directory: in `python storage_engines/disk.py`, `b.log` is written and
   fsynced, then vanishes after the crash.
2. **Torn writes.** A write larger than the device's atomic unit (often 4 KB) can be half
   applied: detect with checksums; repair with a second copy (section 9).
3. **`fsync` errors are not retryable.** On Linux a failed writeback can leave pages marked
   clean, so a retried `fsync` "succeeds" without the data; crash and recover from the log
   instead (the PostgreSQL case study).

**`O_DIRECT`** bypasses the page cache so the engine's buffer pool is the only cache. InnoDB
deployments commonly use it; PostgreSQL has traditionally used buffered I/O next to its
`shared_buffers`. It needs aligned buffers and loses OS read-ahead. `SimDisk.crash()` models all
of the above, and every engine here writes through it. **When not to care:** data you can
rebuild (a cache, see [`../caching/`](../caching/)) needs no fsync at all.

## 3. The simplest database: an append-only log

**The problem.** You need a key-value store by tonight. The simplest correct design:

```python
# log_kv.py, SimplestDB
def put(self, key, value):
    self.seq += 1
    self.disk.append(self.name, encode(self.seq, key.encode(), value.encode()))

def get(self, key):
    found = None
    for _, _, k, _, v in scan_records(self.disk.read_all(self.name)):
        if k == key.encode():
            found = v                       # keep the LAST value: later records win
    return found
```

One sequential append per write, no read-before-write: a Kafka partition, a database WAL and an
event store are this at their core. A delete is appended too, as a *tombstone* (value length
`0xFFFFFFFF`). Every record is `crc32 | seq | key len | value len | key | value`: the CRC finds
a torn tail after a crash, the sequence number says which copy of a key is newer.

**The cost.** `get` reads everything: after 2,000 writes over 500 keys, **one get reads 52,426
bytes, the whole log** (`python storage_engines/log_kv.py`), and the log grows forever. The two
fixes define the field: an **index** (section 4: hash; section 6: sorted files) and
**compaction** (sections 4 and 7). **Use it as-is** for data read sequentially or replayed in
full (logs, audit trails, event streams); **not** for point reads.

## 4. A hash index: Bitcask

**The problem.** Keep the append-only write path, but make `get` one disk read.

**The mechanism.** An in-memory hash table, the **keydir**, maps each key to where its latest
value lives: `(file, value offset, value length, seq)`. This is Bitcask, the engine Basho built
for Riak (Sheehy & Smith, 2010):

```python
# log_kv.py, LogKV
def get(self, key):
    e = self.keydir.get(key.encode())
    if e is None:
        return None                         # absent keys cost ZERO disk reads
    f, off, n, _ = e
    return self.disk.read(f, off, n).decode()   # exactly one I/O
```

The active file is closed ("rolled") at a size limit and never modified again. **Merge**
reclaims garbage: copy the live records of all immutable files into fresh files plus **hint
files** (key, seq, offset, length; no values) for a fast restart, fsync them and the directory,
and only then delete the old files. A crash in between leaves duplicates, never a loss; the
sequence numbers pick the newest copy on recovery.

**The numbers** (`python storage_engines/log_kv.py`): 20,000 writes over 2,000 keys leave 81
files, 1,323,829 bytes on disk for 131,571 live bytes (**space amplification 10.1×**); 100 gets
cost exactly 100 reads; one merge brings space amp to 1.00×; a restart from the hint files
rebuilds all 1,907 keys.

![Bitcask merge](images/bitcask_merge.png)

**What to look at:** left, 40,000 overwrites of 5,000 keys with a merge whenever more than 50%
of the bytes are dead: the footprint climbs from ~0.36 MB (live data) to ~0.7 MB and a merge
drops it back, 7 times. Right, the threshold $d$ trades space for writes: merging at 20% dead
keeps space amp at 1.14× for write amp 8.0; at 90% dead, write amp 1.34× but 4.65× space. A
merge rewrites the live bytes $L$ after about $L \frac{d}{1-d}$ new bytes, so

```math
\text{WA} \approx h \cdot \left(1 + \frac{1-d}{d}\right) = \frac{h}{d}, \qquad h = \frac{\text{record}}{\text{payload}} \approx \frac{18 + 50}{50} \approx 1.35
```

2.7 at $d = 0.5$ (measured 2.97) and 6.8 at $d = 0.2$ (measured 7.97; the active file is
never merged and merges overshoot the threshold).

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
tail): everything after it is untrustworthy (`decode_wal` in `lsm.py`).

```python
# lsm.py, LSMTree._write
rec = encode_wal_record(op, kb, vb)          # crc32 | length | op | key len | key | value
self.disk.append(self.wal_name, rec)
self.unsynced += 1
if self.sync_every and self.unsynced >= self.sync_every:
    self.disk.fsync(self.wal_name)           # the write is durable (acked) only after this
    self.unsynced = 0
self._mem_insert(key, value)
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
    participant E as Engine in lsm.py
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

**Proving it.** `storage_check.py` makes `SimDisk` fail at a random mutating operation, recovers,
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
| periodic fsync | ack now, fsync every N writes or T ms | up to N writes / T ms | Redis `everysec`, Cassandra `commitlog_sync: periodic`, `lsm.py` `every:N` |
| no fsync | rely on OS writeback (or on replicas) | up to ~30 s of writes | Kafka's defaults rely on replication instead |

Group commit is the one to remember: with a 1 ms fsync, one commit per fsync caps at ~1,000
commits/s; 50 commits sharing each fsync give ~50,000/s with no durability loss, for at most
one fsync of extra latency.

![Durability vs fsync policy](images/durability.png)

**What to look at:** left, acknowledged writes lost per power cut (40 crashes per policy):
0.0 with an fsync per write; 1.1 / 3.5 / 12.8 with an fsync every 4 / 16 / 64 writes (below
the naive $(N-1)/2$, partly because every memtable flush, here every 2 KB, also makes all
earlier writes durable); 42 with a never-fsynced WAL;
70 with no WAL (the whole memtable). Right, the price: 1,090 fsyncs per 1,000 writes for full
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
(a skip list in LevelDB/RocksDB, `bisect` here). When full (RocksDB's default
`write_buffer_size` is 64 MB; ours is 4 KB so you can watch), it becomes **immutable**, a new
memtable and WAL take over, and it is written out as one **SSTable** in level 0:

```python
# lsm.py, write_sstable (abridged)
for k, v in items:                       # already sorted
    buf += _enc(k, v)
    if len(buf) >= block_size:           # cut a data block (4 KB in RocksDB, 512 B here)
        emit()                           # block + crc32; remember (first key, offset, length)
...
disk.append(name, index + bloom_bytes + footer)   # sparse index, bloom filter, fixed footer
disk.fsync(name)                                  # durable BEFORE the manifest names it
```

Opening an SSTable reads only its footer, index and bloom filter (kept in RAM); a lookup then
costs **at most one block read per file**. SSTables are immutable, which makes caching,
backup (copy the file), replication and lock-free reads simple.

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

```python
# lsm.py, LSMTree.get_explained (abridged)
for lvl, files in enumerate(self.levels):
    cands = files if lvl == 0 else self._file_for(files, key)   # L0 overlaps; L1+ do not
    for t in cands:
        found, v = t.get(self.disk, key, self.stats)  # key range -> bloom -> index -> 1 block
        if found:
            return v, steps
```

From `lsm_visual.py`, after two flushes and a compaction: `get('grape')` = memtable miss,
L0 `bloom: no`, L1 `bloom: maybe -> 1 block read -> hit`; `get('kiwi')` (deleted and
compacted away) = memtable miss, L0 `bloom: no`, and no L1 file's range covers it: zero reads.

**Range scans** cannot use bloom filters; `scan()` merges an iterator per overlapping source with
`heapq.merge` (newest wins ties) and skips tombstones, so its cost grows with the number of runs
(6.5 reads per 20-key scan leveled, 14 tiered, section 10).

**The numbers** (`python storage_engines/lsm.py`: 60,000 writes over 20,000 keys, 10% deletes,
4 KB memtable, 512 B blocks, 10 bloom bits per key):

| Policy | WA (incl. WAL) | WA (SSTables) | files | levels / runs | space amp | I/O per get | files probed per get |
|---|---|---|---|---|---|---|---|
| leveled | 14.96 | 13.68 | 287 | 4 levels | 1.42 | 0.92 | 5.22 |
| tiered | 6.65 | 5.38 | 10 | 10 runs | 2.54 | 1.02 | 8.12 |

A get *probes* 5–8 files (range and bloom, in RAM) but *reads* about one block: bloom filters
absorb the read amplification, while each user byte becomes ~15 device bytes (section 7). On
real files (`RealDisk`) the same code does 5,000 writes, close and reopen in a few seconds.

**When not to use an LSM-tree:** read-mostly, scan-heavy workloads (a B+tree is simpler and more
predictable), or data that fits in RAM (a hash map plus a snapshot).

## 7. Compaction: leveled vs tiered, and the life of a tombstone

**The problem.** Without compaction L0 gains a file per flush: reads probe them all and
overwritten values and tombstones are never reclaimed. Compaction is the LSM-tree's garbage
collector: a streaming k-way merge (`heapq.merge`) keeping the newest version of each key. Its
policy decides which of R, U, M you pay. The subtle line is when a tombstone may go:

```python
# lsm.py, LSMTree._merge_write
if v is TOMB and (self.drop_tombstones_anywhere or
                  not any(t.min_key <= k <= t.max_key for t in deeper)):
    self.stats.tombstones_dropped += 1
    continue                                # safe: nothing older can exist below
```

A tombstone shadows older values below; drop it early and the key comes back. The check's
negative control (`drop_tombstones_anywhere=True`) resurrects **230 deleted keys** (448 wrong
reads); the correct engine dropped 775 tombstones and none survive in the bottom level.

**Leveled** (LevelDB, RocksDB's default, Cassandra LCS): L0 holds overlapping flushed files; at a
trigger (4 files, RocksDB's default `level0_file_num_compaction_trigger`) L0 is merged into the
overlapping part of L1. Each level $i \ge 1$ is one sorted run of non-overlapping files with a
budget $\text{base} \cdot f^{\,i-1}$ (RocksDB: 256 MB, $f = 10$; ours: 16 KB, 10); an
over-budget level pushes one file (round-robin) into the next. A file moving down overlaps
$f/2$ to $f$ times its size below, all rewritten:

```math
\text{WA}_{\text{leveled}} \approx \underbrace{1}_{\text{WAL}} + \underbrace{1}_{\text{flush}} + \sum_{i=1}^{L-1} \left(\tfrac{f}{2}\text{ to } f\right) \;\Rightarrow\; 10\text{–}30, \qquad \text{space} \approx 1 + \tfrac{1}{f} + \tfrac{1}{f^2} + \dots \approx 1.11
```

(the last level holds ~90% of the data; RocksDB's dynamic level sizing keeps it so, Dong et al.,
CIDR 2017). Reads probe every L0 file plus one file per level.

**Size-tiered** (Cassandra STCS, RocksDB "universal"): merge $T$ similar-size runs into one run of
the next tier. Each byte is rewritten once per tier:

```math
\text{WA}_{\text{tiered}} \approx 2 + \log_T\frac{N}{\text{memtable}}, \qquad \text{runs to probe} \le (T - 1) \cdot \log_T\frac{N}{\text{memtable}}
```

Cheap writes, but a key can sit in every run, reads probe more runs, and merging the largest tier
needs free space equal to its inputs (STCS's rule of thumb: keep up to half the disk free).

![Write and space amplification](images/write_amplification.png)

**What to look at:** 40,000 random writes over 20,000 keys (~2 MB). Left: leveled write
amplification climbs as levels are added (14.5× at fan-out 10) while tiered flattens at ~6.5×.
Fan-out 4 (13.3×) writes *less* than fan-out 10: more levels, each move cheaper; a smaller
multiplier trades space and reads for writes. Right: leveled space amp settles at 1.39×
(fan-out 10) and 1.54× (fan-out 4), above the ideal 1.11 because of 6-byte entry headers, bloom
filters and indexes; tiered is a sawtooth reaching ~2× before each big merge.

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

## 8. Bloom filters and the LSM read path

**The problem.** A get for an absent key reads one block from every file whose key range covers
it: 5–10 random reads to say "not found". Absent-key lookups are common: existence checks,
insert-if-absent, dedup, joins.

**The mechanism.** Each SSTable carries a bloom filter: $m$ bits, $k$ hash functions; `add` sets
$k$ bits and `might_contain` says "maybe" only if all are set (false positives possible, false
negatives never). After $n$ keys a bit is still 0 with probability
$(1 - \frac{1}{m})^{kn} \approx e^{-kn/m}$, so

```math
\text{FPR} \approx \left(1 - e^{-kn/m}\right)^{k}, \qquad k^{*} = \frac{m}{n} \ln 2, \qquad \text{FPR}(k^{*}) = 2^{-k^{*}} \approx 0.6185^{\,m/n}
```

10 bits per key: $k^* = 6.9 \to 7$, FPR $= (1 - e^{-0.7})^7 = 0.82\%$, for 1.25 bytes per key
whatever the key size; each extra 4.8 bits per key divides the FPR by 10. One hash call per key,
split in two (Kirsch & Mitzenmacher, 2006):

```python
# bloom.py, BloomFilter.might_contain
h1, h2 = _two_hashes(key)                 # one blake2b digest -> two 64-bit halves
for i in range(self.k):
    p = (h1 + i * h2) % m                 # the i-th "hash function"
    if not bits[p >> 3] & (1 << (p & 7)):
        return False                      # definitely absent
return True                               # maybe present
```

![Bloom filter FPR](images/bloom_fpr.png)

**What to look at:** left, measured rates (5,000 keys, 100,000 probes) sit on the formula from 1
to 16 bits per key: 14.7% at 4 bits, 2.1% at 8, 0.84% at 10, 0.05% at 16; with the optimal $k$
memory alone sets the FPR ($0.6185^{m/n}$, dotted). Right, at 10 bits per key the FPR is flat
from $k = 5$ to $9$ (0.82% at $k^* \approx 7$) and 9.5% at $k = 1$: being off by one or two
from $k^*$ costs almost nothing.

![Read cost and bloom filters](images/read_cost.png)

**What to look at:** left, absent-key gets on trees built from 30,000 random writes: without
filters the leveled tree reads 2.73 blocks per get and the tiered one 8.0 (one per covering
run); at 10 bits per key, 0.029 and 0.076: ~100× less, ~10× per 5 bits as predicted. Right, as
the tree grows the unfiltered cost is a sawtooth tracking L0 files and runs, while the filtered
cost stays near zero. Wasted reads per absent get ≈ (files probed) × FPR.

Name these refinements: **Monkey** (Dayan et al., SIGMOD 2017) gives small upper levels more
bits per key and the huge last level fewer, minimizing total FPR for fixed memory; RocksDB's
**Ribbon filters** save memory for CPU; **prefix bloom filters** serve scans within a prefix; the
**block cache** makes many "1 I/O" reads free. Blooms do nothing for range scans or present keys.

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

**Height math.** With fan-out $f$ and $b$ keys per leaf:

```math
\text{height} = 1 + \left\lceil \log_f \frac{N}{b} \right\rceil, \qquad N = 10^9,\ b = 100,\ f = 500:\ 1 + \lceil 2.59 \rceil = 4
```

`btree.py` prints, for one billion keys at 100 per leaf: fan-out 16 → 7 levels, 100 → 5,
500 → 4, 1,000 → 4. With 16 KB pages the fan-out is in the hundreds, so **four levels index a
billion rows**, and the internal levels are tiny: $10^7/500 = 20{,}000$ pages (320 MB) above
160 GB of leaves. Cache them and every lookup costs **one** disk read.

**Insert and split.** Insert into the leaf; on overflow split it into two half-full pages and
push a separator up (which may split the parent; a root split adds a level, the only way the
tree grows taller):

```python
# btree.py, BPlusTree._split_leaf
mid = len(node.keys) // 2
right = self._new(leaf=True)
right.keys, right.values = node.keys[mid:], node.values[mid:]
node.keys, node.values = node.keys[:mid], node.values[:mid]
right.next, node.next = node.next, right
return right.keys[0], right     # the separator is COPIED up (it stays in the leaf)
```

An internal split *moves* the middle separator up. Deletes borrow from a sibling or merge two
siblings; the root collapses when it has one child. (Many production B-trees only reclaim
completely empty pages and accept some bloat.)

**Fill factor.** After random inserts leaves average $\ln 2 \approx 69.3\%$ full (Yao, 1978):
`btree.py` measures **69.3%** on 200,000 inserts. So B-trees carry ~1.45× space amplification
from slack; a **bulk load** (what `CREATE INDEX` does) packs leaves to 100%: 3,226 pages instead
of 4,704, height 3 instead of 4. Append-only keys would leave pages half full with 50/50
splits, so engines split the rightmost page unevenly; PostgreSQL B-tree indexes default to a
fill factor of 90% to leave room for updates.

![B+tree height and buffer pool](images/btree_height.png)

**What to look at:** left, height grows in steps of $\log_f N$; the measured heights of
`btree.py` (order 16: 3, 4, 5, 6 levels at 300, 3k, 30k, 300k keys; order 64: 2, 3, 3, 4) sit
on the formula, and 1 billion keys need 4–5 levels at fan-out 256–1,024. Right, page reads per
get on a 100,000-key tree of height 3: no cache costs 3; internal pages are only **2.5%** of
the tree, and pinning them gives **0.99** reads per get with a 3% pool, while a plain LRU of the
same size gives 1.47 because random leaf reads keep evicting internal pages. That is why
InnoDB's LRU inserts new pages at a midpoint and PostgreSQL's clock sweep counts usage. Beyond
that, each extra 1% of RAM saves ~1% of reads under uniform access, far more under skew.

**Writes, WAL and torn pages.** An update dirties one leaf (1.05 pages per insert including
splits); the page is written back at a checkpoint and the redo log provides durability. Costs:
a 51-byte update eventually rewrites a 4–16 KB page unless other updates share it before the
checkpoint (34.7× write amplification in section 10), and a 16 KB page can be **torn**. InnoDB
writes pages to a **doublewrite buffer** first; PostgreSQL logs a **full-page image** on the first
change after each checkpoint (`full_page_writes`).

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
`compare.py` runs one workload on every engine (load 20,000 keys in random order, then 40,000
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

![RUM measured](images/rum.png)

**What to look at:** left, nobody reaches the bottom-left corner. Bitcask writes least (2.2×)
but pays in space (2.5×) and scans (38 reads); leveled LSM has the best space (1.4×) and pays in
writes (16×); tiered moves left (6.7×) and up (2.5×); the B+tree has by far the best scans (1.5
reads, marker size) and the worst writes (35×; 286× for one-update CoW transactions). Right,
present-key gets cost ~1 I/O everywhere, so point-read latency does not decide; absent keys
(0, ~0.05, 1) and range scans (a 25× spread) do. Caveats: B+tree write amp falls when updates
share pages before a checkpoint (skewed or sequential keys) and rises with 16 KB pages; its space
amp is the 69% fill factor times 64-byte slots holding 51 bytes; LSM numbers grow by ~5–10 per
extra level. The order is robust, the absolute values are not constants.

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

The middle of the RUM triangle is occupied too. **Bε-trees** (fractal trees: TokuDB, and
file systems such as BetrFS) give each internal B-tree node a message buffer: writes are
appended to the root's buffer and flushed down in batches when a buffer fills, so a write costs
$O\!\left(\frac{\log_B N}{\varepsilon B^{1-\varepsilon}}\right)$ amortized I/Os instead of
$O(\log_B N)$, while reads still follow one root-to-leaf path of $O(\log_B N / \varepsilon)$
nodes (checking buffers on the way). They buy LSM-like write cost
with B-tree-like range scans, at the price of implementation complexity, and illustrate the
conjecture's real message: you choose a *point* on the trade-off curve, and you can tune
between the corners.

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

```python
# columnar.py, ColumnStore.sum_where_country
code = self.country_dict.index(country)          # compare 1-byte codes, not 16-byte strings
total = sum(amount[i] for i in range(self.n) if codes[i] == code)
return total, self.sizes["country"] + self.sizes["amount"]   # bytes read: 2 columns
```

**The numbers** (`python storage_engines/columnar.py`, 200,000 events; bytes):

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
5,000-row time window read 1 of 20 row groups. The vectorized count (one C-level call over the
code column) ran about 25× faster than a row-at-a-time loop on the same machine.

![Row vs column](images/row_vs_column.png)

**What to look at:** left, bytes the query reads: 9.6 MB (rows), 4.0 MB (two raw columns),
0.93 MB (two encoded columns, **10× fewer**); encoding gains as much as column pruning. Right,
low-cardinality strings shrink 25–30×, sorted integers 8×, high-entropy `user_id` and `amount`
not at all: compression follows the data distribution, not the format.

**Parquet** splits a file into large row groups, each column into a *column chunk* of encoded and
compressed pages, with schema and min/max statistics in the footer; nested data is shredded with
the repetition/definition levels of Google's Dremel. **Writes** are the weak spot (one row touches
every column file), so column stores buffer writes in a row-oriented store and merge them in
batches (C-Store, Stonebraker et al., VLDB 2005; ClickHouse MergeTree parts): an LSM-tree again.
**Not for OLTP**: keep the system of record in a row store and feed analytics by CDC or batch
export ([`../stream_processing/`](../stream_processing/)).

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
and values as XORs of consecutive floats, about **1.37 bytes per point** on average instead of
16; Prometheus uses the same idea
([`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md)). For large
values, *key-value separation* (WiscKey, FAST 2016) keeps values in a log outside the LSM-tree so
compaction stops rewriting them; beyond ~1 MB, use an object store
([`../blob_storage/`](../blob_storage/)).

## 13. Choosing a storage engine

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

## 14. Case studies

### Google Bigtable: the LSM-tree goes mainstream

- **Context** — Bigtable served structured data for many Google products (the paper names web
  indexing, Google Earth and Google Finance) as tablets on tablet servers, on top of GFS.
- **Problem** — high write throughput on a file system that is good at appending and reading
  immutable files and bad at in-place updates.
- **What they did** — sections 5–8: commit log + memtable; *minor compactions* flush memtables to
  SSTables (blocks, typically 64 KB, plus a block index loaded at open); *merging* compactions
  bound the file count; a *major* compaction rewrites everything and finally drops deleted
  data; optional bloom filters skip disk reads for absent rows. Each tablet server writes **one**
  commit log for all its tablets (fewer files), and recovery sorts it by tablet first. `lsm.py`
  is a one-tablet toy.
- **Trade-off / what it cost** — reads merge several SSTables; the shared log complicates recovery.
- **Lesson for your interviews** — "Memtable plus immutable sorted files turn random writes into
  sequential ones; compaction and bloom filters buy back the reads."
- **Source** — Chang et al., *Bigtable: A Distributed Storage System for Structured Data*, OSDI 2006.

### Meta: RocksDB and MyRocks replace InnoDB for the social graph

- **Context** — RocksDB was forked from LevelDB at Facebook for server workloads on flash; MyRocks
  is MySQL on RocksDB. Meta migrated its main MySQL tier for the social graph (UDB) to it.
- **Problem** — the fleet was bound by flash space and endurance, not CPU: InnoDB leaves pages
  partly empty (section 9), compresses pages awkwardly and rewrites whole pages per update.
- **What they did** — leveled compaction tuned for space (dynamic level sizing, space amp near
  1.1), stronger compression on the bottom level, bloom filters, and a long migration with shadow
  traffic and data checks. They reported roughly halving storage versus compressed InnoDB, with
  much lower write amplification.
- **Trade-off / what it cost** — more CPU for compaction and compression, more tuning knobs,
  behaviour differences from InnoDB.
- **Lesson for your interviews** — "For space-bound OLTP on flash an LSM engine can halve storage;
  the price is CPU and compaction management: a \$/GB decision."
- **Source** — Matsunobu, Dong & Lee, *MyRocks: LSM-Tree Database Storage Engine Serving
  Facebook's Social Graph*, VLDB 2020; Dong et al., *Optimizing Space Amplification in RocksDB*,
  CIDR 2017.

### Discord: tombstones in Cassandra, then ScyllaDB

- **Context** — messages moved from MongoDB to Cassandra in 2016 (described in a 2017 post),
  partitioned by `(channel_id, time bucket)`; the cluster grew from 12 nodes in 2017 to 177 nodes
  holding trillions of messages by 2022.
- **Problem** — about six months after the move, reading a channel whose messages had been
  bulk-deleted meant scanning millions of tombstones (section 7): one channel with a single
  live message took 20 s to load, with constant 10 s stop-the-world GC pauses. By 2022, hot
  partitions, compaction falling behind and GC pauses made latency unpredictable and on-call
  heavy.
- **What they did** — first: cut the tombstone lifetime (`gc_grace_seconds`) from 10 to 2 days,
  since repairs ran nightly, and stopped scanning empty buckets. 2023: moved to ScyllaDB (a
  Cassandra-compatible LSM engine in C++, no JVM GC, shard per core) behind Rust data services
  that coalesce identical concurrent reads. They report 177 Cassandra nodes becoming 72 ScyllaDB
  nodes, and p99 historical-message reads going from 40–125 ms to about 15 ms. Fittingly, the
  migration stalled at 99.9999% on token ranges full of never-compacted tombstones until they
  compacted them.
- **Trade-off / what it cost** — migrating trillions of rows, new services to own; still an
  LSM-tree, so tombstones and compaction still need design.
- **Lesson for your interviews** — "An LSM delete is a write that reads must step over until
  compaction; design partitions and tombstone lifetimes for delete-heavy patterns."
- **Source** — Discord engineering blog, *How Discord Stores Billions of Messages* (2017) and
  *How Discord Stores Trillions of Messages* (2023).

### InnoDB: clustered B+trees and the doublewrite buffer

- **Context** — MySQL's default engine: a table *is* a B+tree on the primary key (16 KB pages,
  rows in the leaves); secondary-index leaves store the primary key.
- **Problem** — a 16 KB page write can be torn by a power cut, and redo records assume a valid
  base page, so redo alone cannot repair it.
- **What they did** — redo log plus the **doublewrite buffer**: dirty pages are written to a
  doublewrite area and synced *before* the in-place write; recovery restores a torn page from
  its copy, then applies redo (section 9).
- **Trade-off / what it cost** — pages are written twice (the doublewrite part sequentially);
  random primary keys (UUIDv4) split leaves all over the index; secondary lookups descend twice.
- **Lesson for your interviews** — "Random UUID primary keys hurt clustered B-trees; prefer
  time-ordered IDs" ([`../partitioning/`](../partitioning/) covers Snowflake-style IDs).
- **Source** — MySQL Reference Manual, *Doublewrite Buffer* and *Clustered and Secondary Indexes*.

### Uber: write amplification moves a company from Postgres to MySQL

- **Context** — Uber's 2016 post on moving its core storage (the Schemaless layer) from
  PostgreSQL to MySQL.
- **Problem** — a PostgreSQL UPDATE writes a new tuple version and index entries point at
  physical tuple locations, so an update could need new entries in every index (unless the
  heap-only-tuple optimization applies), all WAL-logged, and the physical WAL shipped it all to
  replicas across data centers. The post also cites replica MVCC and upgrade pain.
- **What they did** — moved to MySQL/InnoDB, whose secondary indexes point at the primary key, so
  an update that does not touch indexed columns rewrites only the clustered row; logical
  row-based replication.
- **Trade-off / what it cost** — secondary lookups descend twice; the post was widely debated and
  the answer depends on index count and how often indexed columns change.
- **Lesson for your interviews** — "Physical vs logical row pointers in indexes decide the write
  amplification of updates: count your indexes before your QPS."
- **Source** — Evan Klitzke, *Why Uber Engineering Switched from Postgres to MySQL*, Uber
  Engineering blog, 2016.

### Amazon Aurora: the log is the database

- **Context** — AWS's MySQL- and PostgreSQL-compatible database on storage spread across
  availability zones.
- **Problem** — a classic engine on networked storage turns each write into many network I/Os
  (redo, pages, doublewrite, binlog), mirrored again for replication.
- **What they did** — the database sends only **redo log records** to storage; storage is split
  into 10 GB segments replicated 6 ways across 3 AZs (write quorum 4/6, read quorum 3/6); storage
  nodes apply the log to materialize pages in the background, so the database writes no pages,
  does no checkpoints and does not replay the log before serving after a crash.
- **Trade-off / what it cost** — a purpose-built storage service, one writer per cluster, platform
  lock-in.
- **Lesson for your interviews** — "If the WAL is durable and replicated, pages are a cache you
  can rebuild" (section 5 plus the quorums of [`../replication/`](../replication/)).
- **Source** — Verbitski et al., *Amazon Aurora: Design Considerations for High Throughput
  Cloud-Native Relational Databases*, SIGMOD 2017.

### Basho Riak: Bitcask as the default backend

- **Context** — Riak, a Dynamo-style key-value store, shipped Bitcask as its default per-node engine.
- **Problem** — predictable low latency, high write throughput, trivial crash recovery.
- **What they did** — section 4 exactly: append-only files with CRCs, an in-memory keydir, merge
  with hint files.
- **Trade-off / what it cost** — all keys in RAM, no ordered scans; Riak also offered a LevelDB
  backend for larger keyspaces and for its secondary indexes.
- **Lesson for your interviews** — "Log plus hash index is the simplest fast engine; do the keydir
  RAM math first."
- **Source** — Sheehy & Smith, *Bitcask: A Log-Structured Hash Table for Fast Key/Value Data*,
  Basho, 2010.

### PostgreSQL "fsyncgate" (2018): when fsync does not mean what you think

- **Context** — PostgreSQL writes data files through the page cache and fsyncs them at each
  checkpoint, after which the WAL that could rebuild them may be recycled.
- **Problem** — in 2018 developers found that on Linux, after a failed writeback, `fsync` reports
  the error once and the kernel may then treat the pages as clean. PostgreSQL retried at the next
  checkpoint, the retry "succeeded", the checkpoint completed while the data had never reached
  disk: silent data loss without a bug in PostgreSQL's own logic.
- **What they did** — PANIC on fsync failure and recover from the WAL instead of retrying (minor
  releases in early 2019, with a `data_sync_retry` setting). Later research found many storage
  systems mishandling fsync errors.
- **Trade-off / what it cost** — a crash-restart on storage errors instead of limping on.
- **Lesson for your interviews** — "On any fsync failure, crash and recover from the log; never
  retry and continue."
- **Source** — Jonathan Corbet, *PostgreSQL's fsync() surprise*, LWN.net, 2018; PostgreSQL
  release notes, 2019; Rebello et al., *Can Applications Recover from fsync Failures?*, USENIX
  ATC 2020.

## 15. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing an engine | names LSM vs B-tree and their textbook trade-off | maps the workload's read/write/scan mix and key distribution to R, U, M with numbers | asks what the data will look like in 3 years and which cost will dominate the bill then |
| Durability | "we fsync the WAL" | group commit, torn pages, directory fsync, replication vs local fsync | defines the durability contract per data class and proves it with fault injection in CI |
| Capacity and cost | sizes disk for the data | adds space amp, replication and compaction headroom; checks SSD endurance | turns R/U/M into $ per month and per request and picks the knob with the best $ return |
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
- **The question behind the question:** "Which database?" asks whether you can derive the answer
  from access patterns and costs, and know what will page you at 3 a.m.

## 16. Practical tips, debugging and common interview mistakes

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

## 17. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. Define read, write and space amplification. What does the RUM conjecture say?
   <details><summary>Answer</summary>

   Read amp: disk reads per lookup. Write amp: device bytes / application bytes. Space amp: disk
   bytes / live bytes. RUM (Athanassoulis et al., 2016): optimize at most two of Read, Update,
   Memory. Section 10: Bitcask WA 2.2 but 38 reads per scan; leveled LSM space 1.4 but WA 16;
   B+tree scans in 1.5 reads but WA 35.

   </details>

2. Why is random I/O so much more expensive than sequential on an HDD? On an SSD?
   <details><summary>Answer</summary>

   HDD: a seek plus half a rotation per random I/O (~5–10 ms), ~100–200 IOPS × 4 KB ≈ 0.5 MB/s
   versus 100–250 MB/s streaming, a 300–500× gap. SSD: no seek, so random reads are cheap, but
   flash erases in large blocks, so scattered small writes cause FTL garbage collection (device
   write amplification) and wear.

   </details>

3. What does `fsync` guarantee, and what three mistakes do engines make around it?
   <details><summary>Answer</summary>

   Data and metadata of that file reach stable storage before it returns. Mistakes: acking before
   fsync; not fsyncing the directory after creating/renaming a file (it can vanish, see
   `disk.py`); retrying a failed fsync and continuing (Linux may have dropped the dirty pages:
   PostgreSQL's fsyncgate; crash and replay the log instead).

   </details>

4. Design the simplest durable key-value store. What does it cost?
   <details><summary>Answer</summary>

   Append CRC-framed put/delete records to a log, fsync, ack; `get` scans and keeps the last
   value. Writes: one sequential append. Reads: O(log size), 52 KB per get after 2,000 writes in
   `log_kv.py`. Unbounded growth. Add an index for reads and compaction for space.

   </details>

5. How does Bitcask work, and when would you not use it?
   <details><summary>Answer</summary>

   Append-only files + in-memory keydir (key → file, offset, size, seq): 1 read per get, 0 for
   absent keys; merge with hint files reclaims space. Not when keys exceed RAM (~50–60 GB per
   billion 20-byte keys), when you need range scans, or when restart time per key matters.

   </details>

6. What is a write-ahead log and how does recovery use it?
   <details><summary>Answer</summary>

   Append and fsync a description of each change before applying or acknowledging it. Recovery
   loads the last consistent state (checkpoint or MANIFEST) and replays newer log records up to
   the first bad CRC/length. `lsm.py` then flushes the replayed memtable and starts a fresh WAL.

   </details>

7. What is a torn write? How do you detect and repair one?
   <details><summary>Answer</summary>

   A write bigger than the device's atomic unit, partly applied by a crash. Detect with
   checksums per record or page. Repair: for logs, cut the tail and never append after it; for
   in-place pages, keep a second copy (InnoDB doublewrite) or a full page image in the WAL
   (PostgreSQL `full_page_writes`).

   </details>

8. Explain group commit and estimate its effect with a 1 ms fsync.
   <details><summary>Answer</summary>

   Concurrent committers wait for one shared fsync. One commit per fsync caps at ~1,000/s; 50
   per fsync gives ~50,000/s with no loss, at up to one fsync of extra latency. Periodic fsync
   (Redis `everysec`, `every:N`) acks before the fsync and loses acked writes (1.1–12.8 per crash
   in the durability figure).

   </details>

9. Walk through the write and read paths of an LSM-tree.
   <details><summary>Answer</summary>

   Write: WAL append (+ fsync policy), sorted memtable; when full, freeze it, new WAL, write an
   L0 SSTable, swap the MANIFEST, delete the old WAL; compaction merges downward. Read: memtable,
   immutable memtable, L0 newest first, one file per deeper level; per file: key range → bloom →
   sparse index → one block; stop at the first hit (a tombstone means deleted).

   </details>

10. What is in an SSTable, and why is its index sparse?
    <details><summary>Answer</summary>

    Sorted, checksummed (often compressed) data blocks, an index of each block's first key and
    offset, a bloom filter and a footer. Sorted order means you only need the right block: one
    entry per 4 KB block instead of per key (~40× less RAM at 100-byte records), at most one block
    read per file.

    </details>

11. Leveled vs size-tiered compaction?
    <details><summary>Answer</summary>

    Leveled: one non-overlapping sorted run per level, levels ~10× apart; WA ~10–30, space ~1.1,
    few files per read. Tiered: merge T similar-size runs; WA ≈ number of tiers (6.7 vs 15.8
    measured), space up to ~2×, more runs per read. Leveled for read/space, tiered for writes,
    time-window for TTL'd time series.

    </details>

12. Estimate leveled write amplification for fan-out 10 and 4 levels.
    <details><summary>Answer</summary>

    WAL 1 + flush 1 + 3 level moves × (f/2 to f) = 3 × (5 to 10): total ~17–32. Measured 14.5–15.8
    with 3–4 levels. A smaller fan-out (4) gives more but cheaper levels: 13.3 measured.

    </details>

13. When can a tombstone be dropped? What is `gc_grace_seconds` for?
    <details><summary>Answer</summary>

    Only when no older file below can hold the key; otherwise the old value resurrects (our
    negative control brought back 230 deleted keys). In replicated Cassandra, also only after
    repair has had time to copy the tombstone to replicas that missed the delete:
    `gc_grace_seconds`, 10 days by default.

    </details>

14. Derive the bloom filter FPR and optimal k. Bits per key for 1%?
    <details><summary>Answer</summary>

    A bit stays 0 with probability $e^{-kn/m}$; FPR $= (1-e^{-kn/m})^k$, minimized at
    $k = (m/n)\ln 2$, giving $0.6185^{m/n}$. For 1%: $m/n = \ln 100 / \ln(1/0.6185) \approx 9.6$
    bits, k = 7. Measured 0.84% at 10 bits.

    </details>

15. RAM for the filters and index of a 1-billion-key LSM-tree with 100-byte records?
    <details><summary>Answer</summary>

    Bloom at 10 bits/key: 1.25 GB. Index: 100 GB / 4 KB = 25M blocks × ~30 B = 0.75 GB. ~2 GB per
    node, versus 50+ GB for a Bitcask keydir of the same keys.

    </details>

16. Height of a B+tree for 1 billion keys with 16 KB pages?
    <details><summary>Answer</summary>

    Fan-out ~500–1,000. With 100 keys per leaf: $10^7$ leaves, $\lceil \log_{500} 10^7 \rceil = 3$
    internal levels, height 4. Internal pages ≈ 20,000 × 16 KB = 320 MB: cache them and a lookup
    is one I/O.

    </details>

17. Why are B+tree leaves ~69% full after random inserts? What do you do about it?
    <details><summary>Answer</summary>

    Pages are half full after a split and fill until the next; the average is $\ln 2 \approx 69.3\%$
    (Yao 1978; 69.3% measured). Bulk-load sorted data (3,226 vs 4,704 pages), split the rightmost
    page unevenly for append-mostly keys, use a fill factor < 100% if rows grow in place.

    </details>

18. Why does InnoDB need a doublewrite buffer if it has a redo log?
    <details><summary>Answer</summary>

    Redo records modify a page and assume the base page is intact; a torn 16 KB page is neither
    old nor new. The doublewrite copy, synced before the in-place write, restores the page, then
    redo applies. PostgreSQL logs full page images instead.

    </details>

19. How does LMDB commit without a WAL, and what does it cost?
    <details><summary>Answer</summary>

    Copy-on-write: copy the leaf and every ancestor, then atomically publish the new root; a crash
    leaves the old root valid and readers use old roots as lock-free snapshots. Cost: `height`
    pages per update (3.02 vs 1.05 in place), WA 286× for one-update transactions vs 34× with
    1,000 per transaction, a single writer, free-page tracking.

    </details>

20. LSM or B+tree for (a) 1M metric points/s, (b) a ledger with range queries per account,
    (c) "was this URL crawled?" over 10 billion keys?
    <details><summary>Answer</summary>

    (a) LSM-like TSDB, time-partitioned blocks, Gorilla encoding, retention by dropping files.
    (b) B+tree RDBMS: transactions, range scans, steady latency, modest write volume. (c) LSM with
    bloom filters (absent keys cost ~0.01–0.05 reads) or a sharded bloom filter in front
    ([`../probabilistic/`](../probabilistic/)).

    </details>

21. Why do column stores scan 10× fewer bytes, and why are they bad at OLTP?
    <details><summary>Answer</summary>

    Only the queried columns are read (4.0 of 9.6 MB) and single-typed columns encode well
    (0.93 MB); zone maps skip row groups. A single-row read or write touches every column file
    and breaks encodings, so writes are buffered in a row-oriented delta store.

    </details>

22. p99 reads on Cassandra doubled over a month, traffic unchanged. What do you check?
    <details><summary>Answer</summary>

    Tombstones scanned per read (deletes, TTLs, queue-like use), SSTables per read and pending
    compactions, partition sizes (hot/wide), GC pauses, bloom false-positive ratio, disk
    utilization. Fixes: compaction strategy (TWCS for TTL data), partitions that bound
    tombstones, shorter `gc_grace_seconds` if repairs allow, capacity.

    </details>

23. A team switches MySQL primary keys from auto-increment to UUIDv4. What happens?
    <details><summary>Answer</summary>

    Rows are clustered by primary key, so inserts hit random leaves: more splits, ~69% fill, every
    leaf hot for writes, more dirty pages per checkpoint, and every secondary index carries the
    16-byte key. Use time-ordered IDs (UUIDv7, Snowflake).

    </details>

24. (Principal) A 300 TB replicated LSM cluster dominates your storage bill. Where do you look?
    <details><summary>Answer</summary>

    Space amp by level and table (obsolete versions, tombstones, tiered duplicates), compression
    per level (strong on the bottom ~90%), TTLs and whether expired data is dropped as whole
    files, replication factor per data class, large values that belong in object storage. Price
    each lever in \$/month and test on a subset of nodes.

    </details>

25. (Principal) How do you migrate production from one storage engine to another with no downtime?
    <details><summary>Answer</summary>

    Replicate or dual-write into the new engine (CDC), bulk-load history, verify with continuous
    data diffs and shadow reads (results and latency), cut reads over per shard with rollback,
    then retire the old writes. Set exit criteria (p99, space, CPU, errors) first; MyRocks and
    Discord's ScyllaDB migrations followed this shape.

    </details>

## 18. Exercises

1. **Break it (fsync).** In `lsm.py` `write_sstable`, delete `disk.fsync(name)`. Predict, then run
   `storage_check.py`: the manifest can now name an SSTable whose bytes were still in the page
   cache, so after a simulated power cut recovery dies with an `IOError` (`bad footer`). Why does
   the directory sync in `_commit_manifest` not save you?
2. **Break it (torn tail).** In `LSMTree._recover`, replace the final `self.flush()` with code that
   keeps appending to the newest replayed WAL. A few of the 120 crash recoveries become wrong:
   which acknowledged writes are lost, and why only after a *second* crash?
3. **Break it (separator).** In `BPlusTree._split_leaf`, return `node.keys[-1]` instead of
   `right.keys[0]`. Every B+tree check fails with hundreds of mismatches: why do gets for keys
   equal to the separator descend into the wrong leaf?
4. **Monkey.** Give each LSM level its own bloom bits per key (same total memory as 10 bits/key,
   more on small levels) and beat the uniform allocation on absent-key I/O.
5. **Block cache.** Add an LRU block cache to `LSMTree`; with Zipf-distributed gets, plot reads
   per get vs cache size, and check that cached reads return the same values.
6. **Range tombstones.** Implement `delete_range(lo, hi)` as one record honoured by gets, scans
   and compaction; add a dict-reference check with random range deletes.
7. **Prefix compression.** Store block keys as (shared prefix length, suffix) with a full key
   every 16 entries (LevelDB's restart points); measure the saving on `user%07d` keys.
8. **Key-value separation (WiscKey).** Move values ≥ 256 bytes to a value log with its own
   garbage collection; measure write amplification for 1 KB values before and after.
9. **Time-window compaction.** Compact only within time buckets and delete whole files past a
   TTL; show compaction write amplification near 1 on a metrics-like workload.
10. **Design: the storage layer of a metrics system.** For
    [`../interviews/16-metrics-monitoring.md`](../interviews/16-metrics-monitoring.md), write a
    one-page design doc with the [`../principal/`](../principal/) template: engine, encoding
    (bytes per point), block layout, retention, compaction, disk and RAM per node for 10 million
    active series at 10-second resolution.
11. **Design: a chat message store with deletes.** Choose an engine and key design for a
    Discord-like history (latest 50 messages per channel, bulk moderator deletes); bound the
    tombstones a read can hit in the worst case.

## 19. Resources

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
