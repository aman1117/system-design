"""
A lakehouse table format from scratch: immutable data files on a simulated object store plus an
ordered transaction log committed with put-if-absent (Delta Lake), or a compare-and-swap of a
catalog pointer to immutable metadata (Apache Iceberg).

The key idea (Armbrust et al., "Delta Lake: High-Performance ACID Table Storage over Cloud
Object Stores", VLDB 2020): the table is not the directory listing, it is the log. Version v is
the set of data files you get by replaying log records 0..v (each a list of `add` and `remove`
actions), starting from the newest checkpoint at or below v. A writer
  1. reads the latest version r (and whatever data it needs),
  2. writes new data files under fresh unique names (invisible: nothing references them yet),
  3. tries to create log record r + 1 with an atomic put-if-absent.
If another writer created r + 1 first, the loser reads the winning commit and checks whether it
conflicts with what the loser read or deleted. No conflict: retry as r + 2 without rewriting any
data. Conflict: the operation fails and is re-run on a fresh snapshot. Readers never block: a
snapshot is a fixed list of immutable files.

Conflict rules implemented (Delta Lake's "Concurrency control" documentation):
  ConcurrentAppend        the winner added data files in a partition this transaction read
                          (under WriteSerializable, files from *blind appends* are ignored)
  ConcurrentDeleteRead    the winner removed a file this transaction read
  ConcurrentDeleteDelete  the winner removed a file this transaction also removes
  ConcurrentTransaction   the winner committed for the same streaming appId
  MetadataChanged         the winner changed the schema (a `metaData` action): every concurrent
                          writer fails, even a blind append (ProtocolChanged likewise)

Also here: a checkpoint every 10 commits (Delta's default) plus a `_last_checkpoint` hint; time
travel; compaction (OPTIMIZE: rewrite small files with dataChange=false); vacuum (delete files
the latest version does not reference AND older than a retention threshold, 7 days by default,
because an in-flight writer's staged files are unreferenced too); idempotent streaming writes
with (appId, version) `txn` actions;
per-file min/max statistics for data skipping; Z-order clustering; and an Iceberg-style table
whose commit moves a mutable "current metadata" pointer: safe with compare-and-swap, losing
commits with a plain PUT (last writer wins).

Run:
    python stream_processing/lakehouse.py
"""
from __future__ import annotations

import json
import random
from collections import Counter
from dataclasses import dataclass
from typing import Dict, Iterator, List, Optional, Sequence, Set, Tuple

Row = Tuple[str, int, int, int, int]          # (day, id, x, y, v); `day` is the partition column
COLS = ("day", "id", "x", "y", "v")
STAT_COLS = ("id", "x", "y")
DOMAIN = 1024                                 # x and y are in [0, 1024): 10 bits each


class FileNotFound(KeyError):
    pass


class ObjectStore:
    """An S3-like store: whole-object PUT/GET/DELETE/LIST, strongly consistent, plus the two
    conditional writes table formats rely on. Counts requests: they are what you pay for."""

    def __init__(self) -> None:
        self.objects: Dict[str, object] = {}
        self.requests: Counter = Counter()
        self.clock = 0.0                          # simulated hours; tests advance it
        self.created: Dict[str, float] = {}       # key -> last-modified time (for vacuum)

    def _write(self, key: str, value: object) -> None:
        self.objects[key] = value
        self.created[key] = self.clock

    def put(self, key: str, value: object) -> None:
        self.requests["PUT"] += 1
        self._write(key, value)

    def put_if_absent(self, key: str, value: object) -> bool:     # HTTP If-None-Match: *
        self.requests["PUT"] += 1
        if key in self.objects:
            return False
        self._write(key, value)
        return True

    def put_if_match(self, key: str, expected: object, value: object) -> bool:   # If-Match / CAS
        self.requests["PUT"] += 1
        if self.objects.get(key) != expected:
            return False
        self._write(key, value)
        return True

    def get(self, key: str) -> object:
        self.requests["GET"] += 1
        if key not in self.objects:
            raise FileNotFound(key)
        return self.objects[key]

    def list(self, prefix: str) -> List[str]:
        self.requests["LIST"] += 1
        return sorted(k for k in self.objects if k.startswith(prefix))

    def delete(self, key: str) -> None:
        self.requests["DELETE"] += 1
        self.objects.pop(key, None)
        self.created.pop(key, None)


def file_stats(rows: Sequence[Row]) -> dict:
    """Per-file statistics written into the `add` action: what data skipping reads."""
    idx = [(COLS.index(c), c) for c in STAT_COLS]
    return {"numRecords": len(rows),
            "minValues": {c: min(r[i] for r in rows) for i, c in idx},
            "maxValues": {c: max(r[i] for r in rows) for i, c in idx}}


@dataclass
class Snapshot:
    version: int
    files: Dict[str, dict]                    # path -> its `add` action
    txns: Dict[str, int]                      # streaming appId -> last committed epoch
    removed_at: Dict[str, int]                # tombstones: path -> version that removed it


def apply_actions(snap: Snapshot, actions: List[dict], version: int) -> None:
    for a in actions:
        if "add" in a:
            snap.files[a["add"]["path"]] = a["add"]
            snap.removed_at.pop(a["add"]["path"], None)
        elif "remove" in a:
            snap.files.pop(a["remove"]["path"], None)
            snap.removed_at[a["remove"]["path"]] = version
        elif "txn" in a:
            snap.txns[a["txn"]["appId"]] = a["txn"]["version"]
    snap.version = version


class DeltaTable:
    """A Delta-style table: `<root>/_delta_log/<20-digit version>.json` holds newline-delimited
    JSON actions; data files live under `<root>/day=<d>/`."""

    def __init__(self, store: ObjectStore, root: str = "sales", checkpoint_interval: int = 10):
        self.store, self.root, self.ckpt_every = store, root, checkpoint_interval
        self.log_dir = f"{root}/_delta_log/"
        self._uid = 0                         # stands in for the UUID in every data file name

    def log_key(self, v: int) -> str:
        return f"{self.log_dir}{v:020d}.json"

    def ckpt_key(self, v: int) -> str:
        return f"{self.log_dir}{v:020d}.checkpoint.json"

    def new_data_key(self, day: str) -> str:
        self._uid += 1
        return f"{self.root}/day={day}/part-{self._uid:05d}.parquet"

    def create(self) -> None:
        meta = [{"metaData": {"partitionColumns": ["day"], "schema": list(COLS)}},
                {"commitInfo": {"operation": "CREATE", "readVersion": -1, "isBlindAppend": True,
                                "timestamp": self.store.clock}}]
        assert self.store.put_if_absent(self.log_key(0), encode(meta))

    def read_commit(self, v: int) -> List[dict]:
        return decode(self.store.get(self.log_key(v)))

    def latest_version(self) -> int:
        """List the log. Real clients first read the `_last_checkpoint` hint and list only from
        that version on: zero-padded names sort lexicographically, so it is one LIST request."""
        n = len(self.log_dir)
        versions = [int(k[n:n + 20]) for k in self.store.list(self.log_dir)
                    if k.endswith(".json") and not k.endswith(".checkpoint.json")]
        return max(versions)

    def snapshot(self, version: Optional[int] = None, use_checkpoints: bool = True) -> Snapshot:
        latest = self.latest_version() if version is None else version
        snap, start = Snapshot(-1, {}, {}, {}), 0
        if use_checkpoints:
            n = len(self.log_dir)
            ckpts = [int(k[n:n + 20]) for k in self.store.list(self.log_dir)
                     if k.endswith(".checkpoint.json") and int(k[n:n + 20]) <= latest]
            if ckpts:
                state = json.loads(self.store.get(self.ckpt_key(max(ckpts))))
                snap = Snapshot(state["version"], state["files"], state["txns"],
                                state["removed_at"])
                start = snap.version + 1
        for v in range(start, latest + 1):
            apply_actions(snap, self.read_commit(v), v)
        return snap

    def maybe_checkpoint(self, v: int) -> None:
        """Any client may write checkpoint v: it is a deterministic summary, so racing writers
        produce the same bytes. `_last_checkpoint` is only a hint, so a plain PUT is fine."""
        if v % self.ckpt_every:
            return
        s = self.snapshot(v)
        state = {"version": v, "files": s.files, "txns": s.txns, "removed_at": s.removed_at}
        self.store.put(self.ckpt_key(v), json.dumps(state, sort_keys=True))
        self.store.put(self.log_dir + "_last_checkpoint", json.dumps({"version": v}))

    def begin(self, isolation: str = "write_serializable", **info) -> "Transaction":
        return Transaction(self, isolation, info)

    def history(self) -> List[dict]:
        out = []
        for v in range(self.latest_version() + 1):
            info = next(a["commitInfo"] for a in self.read_commit(v) if "commitInfo" in a)
            out.append(dict(info, version=v))
        return out


def encode(actions: List[dict]) -> str:
    return "\n".join(json.dumps(a, sort_keys=True) for a in actions)


def decode(payload: object) -> List[dict]:
    return [json.loads(line) for line in str(payload).splitlines()]


def read_rows(store: ObjectStore, paths: Sequence[str]) -> List[Row]:
    rows: List[Row] = []
    for p in paths:
        rows.extend(tuple(r) for r in store.get(p))             # type: ignore[union-attr]
    return rows


class Transaction:
    """Optimistic transaction: read a snapshot, stage files, then commit with put-if-absent."""

    def __init__(self, table: DeltaTable, isolation: str, info: dict):
        self.table, self.isolation, self.info = table, isolation, info
        self.snap = table.snapshot()
        self.read_version = self.snap.version
        self.read_partitions: Set[str] = set()
        self.read_files: Set[str] = set()
        self.adds: List[dict] = []
        self.removes: List[str] = []
        self.app: Optional[Tuple[str, int]] = None
        self.metadata: Optional[dict] = None      # a schema change (ALTER TABLE ... ADD COLUMN)
        self.attempts, self.status, self.version = 0, "open", -1

    @property
    def blind_append(self) -> bool:
        return not (self.read_partitions or self.read_files or self.removes or self.metadata)

    def files_in(self, day: str, predicate: bool = True) -> List[str]:
        """List the partition's files. `predicate=True` records a read of the whole partition
        (UPDATE / overwrite); compaction reads only the specific files it rewrites."""
        if predicate:
            self.read_partitions.add(day)
        paths = sorted(p for p, a in self.snap.files.items() if a["partitionValues"]["day"] == day)
        self.read_files.update(paths)
        return paths

    def write_file(self, rows: Sequence[Row], data_change: bool = True) -> str:
        key = self.table.new_data_key(rows[0][0])
        self.table.store.put(key, tuple(rows))
        self.adds.append({"path": key, "partitionValues": {"day": rows[0][0]},
                          "dataChange": data_change, "stats": file_stats(rows)})
        return key

    def remove(self, path: str) -> None:
        self.removes.append(path)

    def set_schema(self, columns: Sequence[str]) -> None:
        """Commit a new table schema (a `metaData` action), like ALTER TABLE ADD COLUMNS."""
        self.metadata = {"partitionColumns": ["day"], "schema": list(columns)}

    def conflict_with(self, winner: List[dict]) -> Optional[str]:
        """`winner` is the commit (list of actions) that took the version this transaction
        tried. Returns the name of the first Delta conflict rule it violates, or None if the
        transaction may rebase to the next version without re-executing. Must honour
        WriteSerializable (ignore the winner's blind appends) vs Serializable, and fail on any
        concurrent metaData/protocol change. Graded by streaming_check.py section 6 (README
        section 6.2)."""
        if any("metaData" in a for a in winner):
            return "MetadataChanged"          # a schema change invalidates every concurrent write
        if any("protocol" in a for a in winner):
            return "ProtocolChanged"
        info = next(a["commitInfo"] for a in winner if "commitInfo" in a)
        added = [a["add"] for a in winner if "add" in a and a["add"]["dataChange"]]
        if self.isolation == "write_serializable" and info["isBlindAppend"]:
            added = []                        # blind appends may be serialized after us
        removed = {a["remove"]["path"] for a in winner if "remove" in a}
        if any(a["partitionValues"]["day"] in self.read_partitions for a in added):
            return "ConcurrentAppend"
        if removed & self.read_files:
            return "ConcurrentDeleteRead"
        if removed & set(self.removes):
            return "ConcurrentDeleteDelete"
        if self.app and any("txn" in a and a["txn"]["appId"] == self.app[0] for a in winner):
            return "ConcurrentTransaction"
        return None

    def actions(self) -> List[dict]:
        acts: List[dict] = [{"metaData": self.metadata}] if self.metadata else []
        acts += [{"remove": {"path": p}} for p in self.removes]
        acts += [{"add": a} for a in self.adds]
        if self.app:
            acts.append({"txn": {"appId": self.app[0], "version": self.app[1]}})
        acts.append({"commitInfo": dict(self.info, readVersion=self.read_version,
                                        isBlindAppend=self.blind_append,
                                        isolationLevel=self.isolation,
                                        timestamp=self.table.store.clock)})
        return acts

    def commit(self, check_conflicts: bool = True) -> Iterator[None]:
        """Generator (it yields between store calls so a scheduler can interleave writers).
        Sets `status` to "committed" or to the name of the conflict."""
        payload, v = encode(self.actions()), self.read_version + 1
        while True:
            self.attempts += 1
            won = self.table.store.put_if_absent(self.table.log_key(v), payload)
            yield
            if won:
                self.status, self.version = "committed", v
                self.table.maybe_checkpoint(v)
                return
            winner = self.table.read_commit(v)                 # someone else is version v
            yield
            conflict = self.conflict_with(winner) if check_conflicts else None
            if conflict:
                self.status = conflict
                return
            v += 1                                             # rebase: data files reused


# --- concurrent writers --------------------------------------------------------------------

@dataclass
class Op:
    op_id: int
    kind: str                                 # append | update | overwrite | compact
    day: str
    rows: Tuple[Row, ...] = ()


def run_op(table: DeltaTable, op: Op, isolation: str, stats: Counter,
           check_conflicts: bool = True) -> Iterator[None]:
    """One table operation, re-run from a fresh snapshot after every conflict."""
    while True:
        txn = table.begin(isolation, operation=op.kind, opId=op.op_id, day=op.day)
        yield
        if op.kind == "append":
            txn.write_file(op.rows)
        elif op.kind == "update":             # UPDATE t SET v = v + 1 WHERE day = :day
            paths = txn.files_in(op.day)
            rows = read_rows(table.store, paths)
            yield
            for p in paths:
                txn.remove(p)
            if rows:
                txn.write_file([(d, i, x, y, v + 1) for d, i, x, y, v in rows])
        elif op.kind == "overwrite":          # INSERT OVERWRITE ... PARTITION (day = :day)
            for p in txn.files_in(op.day):
                txn.remove(p)
            txn.write_file(op.rows)
        elif op.kind == "compact":            # OPTIMIZE ... WHERE day = :day
            paths = txn.files_in(op.day, predicate=False)
            if len(paths) < 2:
                stats["compactions skipped"] += 1
                return
            rows = read_rows(table.store, paths)
            yield
            for p in paths:
                txn.remove(p)
            txn.write_file(rows, data_change=False)
        yield
        yield from txn.commit(check_conflicts)
        stats["log write attempts"] += txn.attempts
        if txn.status == "committed":
            stats["committed"] += 1
            return
        stats[txn.status] += 1
        stats["re-executions"] += 1


def make_ops(n_writers: int, ops_per_writer: int, mix: Dict[str, float], seed: int,
             days: Sequence[str] = ("d0", "d1"), rows_per_op: int = 4) -> List[List[Op]]:
    rng = random.Random(seed)
    kinds, weights = list(mix), list(mix.values())
    plans, next_id = [], 0
    for w in range(n_writers):
        plan = []
        for _ in range(ops_per_writer):
            kind, day = rng.choices(kinds, weights)[0], rng.choice(days)
            next_id += 1
            rows = tuple((day, next_id * 100 + j, rng.randrange(DOMAIN), rng.randrange(DOMAIN), 0)
                         for j in range(rows_per_op)) if kind in ("append", "overwrite") else ()
            plan.append(Op(next_id, kind, day, rows))
        plans.append(plan)
    return plans


@dataclass
class RunResult:
    table: DeltaTable
    ops: Dict[int, Op]
    stats: Counter
    reads: List[Tuple[int, List[Row]]]        # (snapshot version, rows a reader saw)


def run_concurrent(n_writers: int = 6, ops_per_writer: int = 6, seed: int = 0,
                   isolation: str = "serializable",
                   mix: Optional[Dict[str, float]] = None, n_readers: int = 0,
                   check_conflicts: bool = True) -> RunResult:
    """Writers (and optional readers) interleaved step by step by a seeded scheduler."""
    mix = mix or {"append": 0.5, "update": 0.25, "overwrite": 0.1, "compact": 0.15}
    store = ObjectStore()
    table = DeltaTable(store)
    table.create()
    plans = make_ops(n_writers, ops_per_writer, mix, seed)
    ops = {op.op_id: op for plan in plans for op in plan}
    stats: Counter = Counter()
    reads: List[Tuple[int, List[Row]]] = []

    def writer(plan: List[Op]) -> Iterator[None]:
        for op in plan:
            yield from run_op(table, op, isolation, stats, check_conflicts)

    def reader() -> Iterator[None]:
        for _ in range(ops_per_writer):
            snap = table.snapshot()
            yield
            rows: List[Row] = []
            for p in sorted(snap.files):      # file by file, while others commit
                rows.extend(read_rows(store, [p]))
                yield
            reads.append((snap.version, sorted(rows)))

    rng = random.Random(seed + 1)
    procs = [writer(p) for p in plans] + [reader() for _ in range(n_readers)]
    while procs:
        g = rng.choice(procs)
        try:
            next(g)
        except StopIteration:
            procs.remove(g)
    return RunResult(table, ops, stats, reads)


# --- references for the check --------------------------------------------------------------

def replay_ops(ops: Sequence[Op]) -> List[Row]:
    """The logical meaning of each operation, applied one after another: the serial answer."""
    state: Dict[int, Row] = {}
    for op in ops:
        if op.kind == "append":
            state.update((r[1], r) for r in op.rows)
        elif op.kind == "update":
            for k, r in list(state.items()):
                if r[0] == op.day:
                    state[k] = r[:4] + (r[4] + 1,)
        elif op.kind == "overwrite":
            state = {k: r for k, r in state.items() if r[0] != op.day}
            state.update((r[1], r) for r in op.rows)
    return sorted(state.values())


def committed_ops(res: RunResult) -> List[Tuple[int, dict]]:
    return [(h["version"], h) for h in res.table.history() if h.get("opId")]


def log_order(res: RunResult) -> List[Op]:
    return [res.ops[h["opId"]] for _, h in committed_ops(res)]


def write_serializable_order(res: RunResult) -> Tuple[List[Op], int]:
    """WriteSerializable promises a serial order that may differ from the log order only for
    blind appends: an append that a concurrent writer of the same partition did not see is
    serialized after that writer. Returns that order and how many appends moved."""
    hist = committed_ops(res)
    writers = [(v, h) for v, h in hist if not h["isBlindAppend"] and h["operation"] != "compact"]
    keyed, moved = [], 0
    for v, h in hist:
        key = float(v)
        if h["isBlindAppend"]:
            later = [t for t, w in writers if w["day"] == h["day"] and w["readVersion"] < v < t]
            if later:
                key, moved = max(later) + 0.5, moved + 1
        keyed.append((key, res.ops[h["opId"]]))
    keyed.sort(key=lambda kv: kv[0])
    return [op for _, op in keyed], moved


def table_rows(table: DeltaTable, version: Optional[int] = None,
               use_checkpoints: bool = True) -> List[Row]:
    snap = table.snapshot(version, use_checkpoints)
    return sorted(read_rows(table.store, sorted(snap.files)))


# --- idempotent streaming writes (Delta's `txn` action) -------------------------------------

def stream_sink(epochs: int = 20, replay_prob: float = 0.4, use_txn: bool = True,
                seed: int = 0) -> Tuple[int, int]:
    """A streaming job writes one file per epoch; after a crash it re-runs the last epoch
    (the checkpoint did not record the commit). With the txn action the sink skips epochs the
    table already holds. Returns (rows in table, rows expected)."""
    rng = random.Random(seed)
    table = DeltaTable(ObjectStore(), root="clicks")
    table.create()
    epoch = 0
    while epoch < epochs:
        rows = [("d0", epoch * 10 + j, j, j, 0) for j in range(3)]
        txn = table.begin(operation="STREAMING UPDATE", opId=0, day="d0")
        if not (use_txn and txn.snap.txns.get("job-1", -1) >= epoch):
            txn.write_file(rows)
            if use_txn:
                txn.app = ("job-1", epoch)
            for _ in txn.commit():
                pass
        if rng.random() < replay_prob:
            continue                          # crash before the job checkpoint: same epoch again
        epoch += 1
    return len(table_rows(table)), epochs * 3


# --- compaction, vacuum, data skipping, Z-order -----------------------------------------------

def optimize(table: DeltaTable, day: str, target_rows: int = 1000) -> Tuple[int, int]:
    """Rewrite a partition's files into files of up to `target_rows` (dataChange=false)."""
    txn = table.begin(operation="OPTIMIZE", opId=0, day=day)
    paths = txn.files_in(day, predicate=False)
    rows = sorted(read_rows(table.store, paths), key=lambda r: r[1])
    for p in paths:
        txn.remove(p)
    for i in range(0, len(rows), target_rows):
        txn.write_file(rows[i:i + target_rows], data_change=False)
    for _ in txn.commit():
        pass
    assert txn.status == "committed"
    return len(paths), len(txn.adds)


def commit_time(table: DeltaTable, v: int) -> float:
    return next(a["commitInfo"] for a in table.read_commit(v) if "commitInfo" in a)["timestamp"]


SAFE_RETENTION_HOURS = 168.0                  # Delta's default: 7 days


def vacuum(table: DeltaTable, retention_hours: float = SAFE_RETENTION_HOURS,
           retention_check: bool = True) -> int:
    """Delete data files the table no longer needs, at time `store.clock` (hours). A file is
    deleted only if the latest version does not reference it AND it is older than the
    retention threshold: a tombstoned file once its `remove` committed more than
    `retention_hours` ago (versions that recent stay readable: time travel, slow readers), an
    untracked file once it was written more than `retention_hours` ago. Untracked files are
    orphans of failed writers, but also the staged files of a transaction still in flight, which
    is why the age limit matters. Like Delta, refuse a retention under 7 days unless the safety
    check is turned off. Returns the number of files deleted."""
    if retention_check and retention_hours < SAFE_RETENTION_HOURS:
        raise ValueError(f"retention {retention_hours} h < {SAFE_RETENTION_HOURS:.0f} h: "
                         "pass retention_check=False if no transaction or reader runs longer")
    store = table.store
    cutoff = store.clock - retention_hours
    snap = table.snapshot()
    doomed = []
    for k in store.list(table.root + "/day="):
        if k in snap.files:
            continue
        if k in snap.removed_at:
            born = commit_time(table, snap.removed_at[k])     # when it stopped being current
        else:
            born = store.created[k]                           # orphan or in-flight staged file
        if born <= cutoff:
            doomed.append(k)
    for k in doomed:
        store.delete(k)
    return len(doomed)


def hourly_updates(hours: int = 30) -> DeltaTable:
    """A table rewritten by one UPDATE of partition d0 every hour, for vacuum experiments."""
    table = DeltaTable(ObjectStore(), root="hourly")
    table.create()
    for h in range(1, hours + 1):
        table.store.clock = float(h)
        txn = table.begin(operation="UPDATE", opId=h, day="d0")
        rows = read_rows(table.store, txn.files_in("d0"))
        for p in sorted(txn.read_files):
            txn.remove(p)
        txn.write_file([(d, i, x, y, v + 1) for d, i, x, y, v in rows] or [("d0", 1, 0, 0, 0)])
        for _ in txn.commit():
            pass
    return table


def vacuum_during_write(retention_hours: float, txn_hours: float = 3.0,
                        vacuum_after: float = 2.0) -> Tuple[str, bool]:
    """A writer stages a file at hour 30, takes `txn_hours` to commit, and VACUUM runs
    `vacuum_after` hours into it. Returns (commit status, latest version readable)."""
    table = hourly_updates(30)
    table.store.clock = 30.0
    txn = table.begin(operation="WRITE", opId=99, day="d1")
    txn.write_file([("d1", 7, 1, 1, 0)])                      # staged: nothing references it yet
    table.store.clock = 30.0 + vacuum_after
    vacuum(table, retention_hours, retention_check=False)
    table.store.clock = 30.0 + txn_hours
    for _ in txn.commit():
        pass
    try:
        table_rows(table)
        return txn.status, True
    except FileNotFound:
        return txn.status, False


def zorder_key(x: int, y: int, bits: int = 10) -> int:
    """Interleave the bits of x and y (Morton order): nearby (x, y) get nearby keys."""
    z = 0
    for b in range(bits):
        z |= ((x >> b) & 1) << (2 * b) | ((y >> b) & 1) << (2 * b + 1)
    return z


def write_layout(rows: Sequence[Row], layout: str, rows_per_file: int = 100) -> DeltaTable:
    """One table, rows clustered by `layout` ("random", "x" or "zorder") into fixed-size files."""
    table = DeltaTable(ObjectStore(), root=f"t_{layout}")
    table.create()
    order = {"random": lambda r: r[1], "x": lambda r: (r[2], r[3]),
             "zorder": lambda r: zorder_key(r[2], r[3])}[layout]
    data = sorted(rows, key=order)
    txn = table.begin(operation="WRITE", opId=0, day="d0")
    for i in range(0, len(data), rows_per_file):
        txn.write_file(data[i:i + rows_per_file])
    for _ in txn.commit():
        pass
    return table


def scan(table: DeltaTable, col: str, lo: int, hi: int,
         skipping: bool = True) -> Tuple[List[Row], int]:
    """SELECT * WHERE lo <= col <= hi, skipping files whose [min, max] cannot match."""
    snap, i = table.snapshot(), COLS.index(col)
    paths = [p for p, a in sorted(snap.files.items()) if not skipping
             or (a["stats"]["maxValues"][col] >= lo and a["stats"]["minValues"][col] <= hi)]
    rows = [r for r in read_rows(table.store, paths) if lo <= r[i] <= hi]
    return sorted(rows), len(paths)


def skipping_table(n_rows: int = 20000, rows_per_file: int = 100, n_queries: int = 40,
                   width: int = 32, seed: int = 0) -> Dict[str, Dict[str, float]]:
    """Share of files read by range predicates of `width` on x and on y, per layout."""
    rng = random.Random(seed)
    rows = [("d0", i, rng.randrange(DOMAIN), rng.randrange(DOMAIN), 0) for i in range(n_rows)]
    out: Dict[str, Dict[str, float]] = {}
    for layout in ("random", "x", "zorder"):
        table = write_layout(rows, layout, rows_per_file)
        n_files = len(table.snapshot().files)
        q = random.Random(seed + 1)
        out[layout] = {}
        for col in ("x", "y"):
            read = 0
            for _ in range(n_queries):
                lo = q.randrange(DOMAIN - width)
                read += scan(table, col, lo, lo + width - 1)[1]
            out[layout][col] = read / (n_queries * n_files)
    return out


def small_files(commits: int = 60, files_per_commit: int = 8, rows_per_file: int = 5,
                compact_every: Optional[int] = None) -> List[Tuple[int, int]]:
    """A streaming sink: every commit adds `files_per_commit` tiny files (one per writer task).
    Returns (commit, files a full scan must open) after each commit."""
    table = DeltaTable(ObjectStore(), root="events")
    table.create()
    out, next_id = [], 0
    for c in range(1, commits + 1):
        txn = table.begin(operation="STREAMING UPDATE", opId=0, day="d0")
        for _ in range(files_per_commit):
            txn.write_file([("d0", next_id + j, j, j, 0) for j in range(rows_per_file)])
            next_id += rows_per_file
        for _ in txn.commit():
            pass
        if compact_every and c % compact_every == 0:
            optimize(table, "d0")
        out.append((c, len(table.snapshot().files)))
    return out


# --- Iceberg-style pointer commits, and the last-writer-wins negative control ----------------

class PointerTable:
    """Iceberg-style table: every commit writes a new immutable metadata file (here: the full
    file list) and then moves the catalog's mutable `current` pointer to it. The pointer swap
    must be a compare-and-swap (Hive metastore lock, JDBC/REST catalog, S3 If-Match); with a
    plain PUT the last writer wins and silently drops concurrent commits."""

    def __init__(self, store: ObjectStore, root: str = "events", cas: bool = True):
        self.store, self.root, self.cas, self._uid = store, root, cas, 0
        self.pointer = f"{root}/catalog/current"
        first = self._write_meta({"snapshot": 0, "files": []})
        store.put(self.pointer, first)

    def _write_meta(self, meta: dict) -> str:
        self._uid += 1
        key = f"{self.root}/metadata/v{self._uid:05d}.metadata.json"
        self.store.put(key, json.dumps(meta, sort_keys=True))
        return key

    def files(self) -> List[str]:
        return json.loads(self.store.get(self.store.get(self.pointer)))["files"]  # type: ignore

    def append(self, rows: Sequence[Row], stats: Counter) -> Iterator[None]:
        self._uid += 1
        data = f"{self.root}/data/part-{self._uid:05d}.parquet"
        self.store.put(data, tuple(rows))                      # written once, reused on retry
        yield
        while True:
            current = self.store.get(self.pointer)
            meta = json.loads(self.store.get(current))         # type: ignore[arg-type]
            yield
            new = self._write_meta({"snapshot": meta["snapshot"] + 1,
                                    "files": meta["files"] + [data]})
            yield
            if not self.cas:
                self.store.put(self.pointer, new)              # last writer wins
                return
            if self.store.put_if_match(self.pointer, current, new):
                return
            stats["cas retries"] += 1                          # refresh and re-apply the append


def pointer_race(n_writers: int = 6, appends_each: int = 5, cas: bool = True,
                 seed: int = 0) -> Tuple[int, int, int]:
    """Returns (files committed, files expected, CAS retries)."""
    table = PointerTable(ObjectStore(), cas=cas)
    stats: Counter = Counter()

    def writer(w: int) -> Iterator[None]:
        for k in range(appends_each):
            yield from table.append([("d0", w * 1000 + k, 0, 0, 0)], stats)

    rng = random.Random(seed)
    procs = [writer(w) for w in range(n_writers)]
    while procs:
        g = rng.choice(procs)
        try:
            next(g)
        except StopIteration:
            procs.remove(g)
    return len(table.files()), n_writers * appends_each, stats["cas retries"]


def contention(writers: Sequence[int], kind: str, seeds: int = 6,
               ops_per_writer: int = 6) -> List[Tuple[int, float, float]]:
    """(writers, log write attempts per commit, full re-executions per commit) when every
    writer runs `kind` operations on one partition."""
    out = []
    for n in writers:
        att = re = com = 0
        for s in range(seeds):
            plans = make_ops(n, ops_per_writer, {kind: 1.0}, seed=s, days=("d0",))
            table = DeltaTable(ObjectStore())
            table.create()
            seed_txn = table.begin(operation="WRITE", opId=0, day="d0")
            seed_txn.write_file([("d0", -j, j, j, 0) for j in range(1, 11)])
            for _ in seed_txn.commit():
                pass
            stats: Counter = Counter()
            procs = [iter_plan(table, p, stats) for p in plans]
            rng = random.Random(s + 7)
            while procs:
                g = rng.choice(procs)
                try:
                    next(g)
                except StopIteration:
                    procs.remove(g)
            att += stats["log write attempts"]
            re += stats["re-executions"]
            com += stats["committed"]
        out.append((n, att / com, re / com))
    return out


def iter_plan(table: DeltaTable, plan: Sequence[Op], stats: Counter) -> Iterator[None]:
    for op in plan:
        yield from run_op(table, op, "write_serializable", stats)


def main() -> None:
    print("1. A Delta-style table on an object store: the log is the table")
    store = ObjectStore()
    t = DeltaTable(store)
    t.create()
    for rows in ([("d0", 1, 5, 7, 0), ("d0", 2, 900, 3, 0)], [("d1", 3, 40, 40, 0)]):
        txn = t.begin(operation="WRITE", opId=0, day=rows[0][0])
        txn.write_file(rows)
        for _ in txn.commit():
            pass
    print(f"   objects: {sorted(store.objects)}")
    print("   log record 1 (one JSON action per line):")
    for line in str(store.get(t.log_key(1))).splitlines():
        print("     " + line)

    print("\n2. Two writers race to update partition d0 (UPDATE ... SET v = v + 1)")
    a = t.begin("serializable", operation="update", opId=0, day="d0")
    b = t.begin("serializable", operation="update", opId=0, day="d0")
    for txn in (a, b):
        rows = read_rows(store, txn.files_in("d0"))
        for p in sorted(txn.read_files):
            txn.remove(p)
        txn.write_file([(d, i, x, y, v + 1) for d, i, x, y, v in rows])
    for txn, name in ((a, "A"), (b, "B")):
        for _ in txn.commit():
            pass
        print(f"   writer {name}: read version {txn.read_version}, attempts {txn.attempts}, "
              f"status {txn.status}")
    c = t.begin("serializable", operation="update", opId=0, day="d0")
    rows = read_rows(store, c.files_in("d0"))
    for p in sorted(c.read_files):
        c.remove(p)
    c.write_file([(d, i, x, y, v + 1) for d, i, x, y, v in rows])
    for _ in c.commit():
        pass
    print(f"   B re-executed on version {c.read_version}: {c.status} as version {c.version}")
    print(f"   time travel: v at version 2 = {[r[4] for r in table_rows(t, 2) if r[0] == 'd0']}, "
          f"latest = {[r[4] for r in table_rows(t) if r[0] == 'd0']}")

    print("\n3. Concurrency: 6 writers x 6 ops (append/update/overwrite/compact), 2 partitions")
    for iso in ("serializable", "write_serializable"):
        res = run_concurrent(seed=3, isolation=iso)
        order = log_order(res) if iso == "serializable" else write_serializable_order(res)[0]
        ok = table_rows(res.table) == replay_ops(order)
        conflicts = {k: v for k, v in res.stats.items() if k.startswith("Concurrent")}
        print(f"   {iso:18s}: {res.stats['committed']} commits, "
              f"{res.stats['log write attempts']} log writes, conflicts {conflicts}, "
              f"== serial replay: {ok}")

    print("\n4. Pointer commits: compare-and-swap vs plain PUT (last writer wins)")
    for cas in (True, False):
        got, want, retries = pointer_race(cas=cas)
        print(f"   {'CAS' if cas else 'PUT'}: {got}/{want} appends survive, {retries} CAS retries")

    print("\n5. Data skipping: share of files read by a 32-wide range predicate (200 files)")
    for layout, d in skipping_table().items():
        print(f"   layout {layout:7s}: x-predicate {d['x']:6.1%}   y-predicate {d['y']:6.1%}")

    print("\n6. Small files: files a full scan opens after 60 streaming commits of 8 files")
    print(f"   never compacted: {small_files()[-1][1]}; OPTIMIZE every 10 commits: "
          f"{small_files(compact_every=10)[-1][1]}")

    print("\n7. Vacuum: deletes unreferenced files older than the retention threshold")
    t = hourly_updates(200)
    print(f"   200 hourly UPDATEs, VACUUM at hour 200 with 168 h retention: {vacuum(t)} files "
          f"deleted, versions 32-200 still readable")
    for hours in (168.0, 1.0):
        status, ok = vacuum_during_write(hours)
        print(f"   retention {hours:5.0f} h, VACUUM 2 h into a 3 h write: commit {status}, "
              f"table readable afterwards: {ok}")


if __name__ == "__main__":
    main()
