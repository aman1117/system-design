"""
A multi-version (MVCC) key-value store with five isolation levels, built from scratch.

What it builds: every write creates a new *version* of a key, stamped with the transaction that
created it and, once that transaction commits, a commit timestamp. Readers never overwrite and
never block: each read picks the version its isolation level says it may see. Writers take a
row lock (held to commit) so two transactions never have uncommitted writes on the same row.

  READ UNCOMMITTED       read the newest version, even uncommitted ones (dirty reads)
  READ COMMITTED         read the newest *committed* version at the moment of the read
  MYSQL REPEATABLE READ  InnoDB-style: plain reads use the snapshot taken at the first read,
                         but writes, SELECT ... FOR UPDATE and UPDATE x = x + 1 act on the
                         *latest* committed row ("current read"); no write-conflict check
  SNAPSHOT               PostgreSQL REPEATABLE READ: reads from the snapshot; a write to a row
                         that someone else committed after our snapshot aborts us
                         (first-updater-wins, "could not serialize access due to concurrent update")
  SERIALIZABLE           SNAPSHOT + SSI (Cahill 2008, PostgreSQL 9.1+): track read-write
                         anti-dependencies between concurrent transactions and abort one when
                         a transaction has both an incoming and an outgoing one (the "pivot")

Operations (the same for every engine in this folder): ("read", k), ("write", k, v),
("scan", lo, hi) for keys lo <= k < hi, ("increment", k, d) = UPDATE SET v = v + d,
("read_for_update", k) = SELECT ... FOR UPDATE. `vacuum()` garbage-collects versions that no
active snapshot can see, which is exactly what PostgreSQL's VACUUM does.

Key idea: snapshot isolation is cheap (readers never wait) and prevents most anomalies, but it
checks only write-write conflicts, so two transactions that read overlapping data and write
*different* rows (write skew) both commit. SSI adds the missing read-write check.

Run:
    python databases/mvcc.py
"""
from __future__ import annotations

from scheduler import Aborted, Blocked

LEVELS = ("READ UNCOMMITTED", "READ COMMITTED", "MYSQL REPEATABLE READ", "SNAPSHOT",
          "SERIALIZABLE")
FIRST_UPDATER_WINS = ("SNAPSHOT", "SERIALIZABLE")


class Version:
    __slots__ = ("value", "creator", "commit_ts")

    def __init__(self, value, creator, commit_ts):
        self.value = value
        self.creator = creator
        self.commit_ts = commit_ts

    def __repr__(self):
        ts = "uncommitted" if self.commit_ts is None else f"ts={self.commit_ts}"
        return f"{self.value!r}@{self.creator or 'init'}({ts})"


class Txn:
    def __init__(self, name, level, seq):
        self.name = name
        self.level = level
        self.seq = seq
        self.start_ts = None
        self.commit_ts = None
        self.status = "active"
        self.writes = {}
        self.in_rw = set()
        self.out_rw = set()

    def __repr__(self):
        return f"Txn({self.name}, {self.level}, {self.status})"


class MVCCStore:
    def __init__(self, initial=None, level="SNAPSHOT", track_ranges=True):
        assert level in LEVELS, level
        self.level = level
        self.track_ranges = track_ranges
        self.clock = 0
        self.versions = {k: [Version(v, None, 0)] for k, v in (initial or {}).items()}
        self.locks = {}
        self.txns = {}
        self.readers = {}
        self.range_readers = []
        self.seq = 0
        self.stats = {"commits": 0, "aborts": 0, "versions_vacuumed": 0}

    # ---- transaction lifecycle ----------------------------------------------------------
    def begin(self, name, level=None):
        tx = Txn(name, level or self.level, self.seq)
        self.seq += 1
        self.txns[name] = tx
        return tx

    def _snapshot(self, tx):
        """PostgreSQL takes the snapshot at the first statement of any kind; InnoDB builds its
        read view at the first *consistent* (plain) read, so locking reads come before it."""
        if tx.start_ts is None:
            tx.start_ts = self.clock
        return tx.start_ts

    def commit(self, tx):
        """Commit `tx`: under SERIALIZABLE first abort it (raise Aborted) if _dangerous (an SSI
        pivot with both in- and out- rw-antidependencies); else take its snapshot if it has none,
        tick self.clock, stamp commit_ts on every uncommitted version tx created, release its
        row locks, count stats["commits"]. README sections 8-9; graded by transactions_check
        sections 2-4 and 6 (anomaly matrix, random histories, lost updates, vacuum)."""
        if tx.level == "SERIALIZABLE" and self._dangerous(tx):
            self._abort(tx)
            raise Aborted("could not serialize access due to read/write dependencies "
                          "among transactions (SSI pivot)")
        self._snapshot(tx)
        self.clock += 1
        tx.commit_ts = self.clock
        for key in tx.writes:
            for v in self.versions[key]:
                if v.creator == tx.name and v.commit_ts is None:
                    v.commit_ts = tx.commit_ts
        tx.status = "committed"
        self._release(tx)
        self.stats["commits"] += 1

    def abort(self, tx, reason="abort"):
        if tx.status == "active":
            self._abort(tx)

    def _abort(self, tx):
        for key in tx.writes:
            self.versions[key] = [v for v in self.versions[key]
                                  if not (v.creator == tx.name and v.commit_ts is None)]
            if not self.versions[key]:
                del self.versions[key]
        tx.status = "aborted"
        self._release(tx)
        self.stats["aborts"] += 1

    def _release(self, tx):
        for key in tx.writes:
            if self.locks.get(key) == tx.name:
                del self.locks[key]

    # ---- visibility ---------------------------------------------------------------------
    def _newest_committed(self, key):
        best = None
        for v in self.versions.get(key, ()):
            if v.commit_ts is not None and (best is None or v.commit_ts > best.commit_ts):
                best = v
        return best

    def visible(self, tx, key):
        """The Version of `key` that `tx` may read (or None): its own uncommitted write first;
        READ UNCOMMITTED -> newest version; READ COMMITTED -> newest committed now; otherwise the
        newest version with commit_ts <= tx's snapshot (taken on first use). Pure: no locks.
        README section 8; graded by transactions_check section 2 (anomaly x level matrix), the
        SNAPSHOT consistent-snapshot line of section 3 and the vacuum lines of section 6."""
        chain = self.versions.get(key, ())
        own = [v for v in chain if v.creator == tx.name and v.commit_ts is None]
        if own:
            return own[-1]
        if tx.level == "READ UNCOMMITTED":
            return chain[-1] if chain else None
        if tx.level == "READ COMMITTED":
            return self._newest_committed(key)
        snap = self._snapshot(tx)
        best = None
        for v in chain:
            if v.commit_ts is not None and v.commit_ts <= snap:
                if best is None or v.commit_ts > best.commit_ts:
                    best = v
        return best

    def _value(self, version):
        return None if version is None else version.value

    # ---- SSI bookkeeping ----------------------------------------------------------------
    def _concurrent(self, a, b):
        """True if neither transaction committed before the other took its snapshot."""
        def before(x, y):
            return (x.status == "committed" and y.start_ts is not None
                    and x.commit_ts <= y.start_ts)
        return not before(a, b) and not before(b, a)

    def _live(self, names):
        return any(self.txns.get(n) is None or self.txns[n].status != "aborted" for n in names)

    def _dangerous(self, tx):
        return self._live(tx.in_rw) and self._live(tx.out_rw)

    def _rw_edge(self, reader, writer, actor):
        """reader read a version that writer overwrote: reader -rw-> writer."""
        if reader.name == writer.name or "aborted" in (reader.status, writer.status):
            return
        if reader.level != "SERIALIZABLE" or writer.level != "SERIALIZABLE":
            return
        if not self._concurrent(reader, writer):
            return
        reader.out_rw.add(writer.name)
        writer.in_rw.add(reader.name)
        for t in (reader, writer):
            if t.status == "committed" and self._dangerous(t):
                self._abort(actor)
                raise Aborted(f"SSI: committed pivot {t.name} would be part of a cycle")

    def _note_read(self, tx, key):
        if tx.level != "SERIALIZABLE":
            return
        self.readers.setdefault(key, set()).add(tx.name)
        snap = self._snapshot(tx)
        for v in self.versions.get(key, ()):
            newer = v.commit_ts is None or v.commit_ts > snap
            if newer and v.creator is not None and v.creator != tx.name:
                self._rw_edge(tx, self.txns[v.creator], tx)

    def _note_write(self, tx, key):
        if tx.level != "SERIALIZABLE":
            return
        names = set(self.readers.get(key, ()))
        if self.track_ranges:
            names |= {n for n, lo, hi in self.range_readers if lo <= key < hi}
        for name in sorted(names, key=str):
            reader = self.txns.get(name)
            if reader is not None:
                self._rw_edge(reader, tx, tx)

    # ---- operations ---------------------------------------------------------------------
    def execute(self, tx, op):
        if tx.status != "active":
            raise Aborted("transaction is not active")
        if tx.level in FIRST_UPDATER_WINS:
            self._snapshot(tx)
        kind = op[0]
        if kind == "read":
            self._note_read(tx, op[1])
            return self._value(self.visible(tx, op[1]))
        if kind == "scan":
            return self._scan(tx, op[1], op[2])
        if kind == "write":
            self._lock_for_write(tx, op[1])
            self._install(tx, op[1], op[2])
            return None
        if kind == "increment":
            self._lock_for_write(tx, op[1])
            base = self._current_read(tx, op[1])
            self._install(tx, op[1], (base or 0) + op[2])
            return (base or 0) + op[2]
        if kind == "read_for_update":
            if op[1] not in self.versions:
                return None  # row locks lock rows; a missing row has nothing to lock
            self._lock_for_write(tx, op[1])
            self._hold_lock(tx, op[1])
            return self._current_read(tx, op[1])
        raise ValueError(f"unknown op {op}")

    def _scan(self, tx, lo, hi):
        if tx.level == "SERIALIZABLE" and self.track_ranges:
            self.range_readers.append((tx.name, lo, hi))
        out = []
        for key in sorted(self.versions):
            if lo <= key < hi:
                self._note_read(tx, key)
                value = self._value(self.visible(tx, key))
                if value is not None:
                    out.append((key, value))
        return tuple(out)

    def _lock_for_write(self, tx, key):
        holder = self.locks.get(key)
        if holder is not None and holder != tx.name:
            raise Blocked({holder})
        if tx.level in FIRST_UPDATER_WINS:
            newest = self._newest_committed(key)
            if newest is not None and newest.commit_ts > self._snapshot(tx):
                self._abort(tx)
                raise Aborted("could not serialize access due to concurrent update")

    def _hold_lock(self, tx, key):
        self.locks[key] = tx.name
        tx.writes.setdefault(key, False)

    def _current_read(self, tx, key):
        """The value an UPDATE or a locking read acts on."""
        own = tx.writes.get(key)
        if own:
            return self._value(self.visible(tx, key))
        if tx.level in FIRST_UPDATER_WINS:
            self._note_read(tx, key)
            return self._value(self.visible(tx, key))
        return self._value(self._newest_committed(key))

    def _install(self, tx, key, value):
        self._note_write(tx, key)
        self._hold_lock(tx, key)
        chain = self.versions.setdefault(key, [])
        for v in chain:
            if v.creator == tx.name and v.commit_ts is None:
                v.value = value
                break
        else:
            chain.append(Version(value, tx.name, None))
        tx.writes[key] = True

    # ---- inspection and garbage collection ------------------------------------------------
    def committed_state(self):
        out = {}
        for key in self.versions:
            v = self._newest_committed(key)
            if v is not None and v.value is not None:
                out[key] = v.value
        return out

    def version_count(self):
        return sum(len(chain) for chain in self.versions.values())

    def horizon(self):
        """Oldest snapshot any active transaction may still read from."""
        active = [t.start_ts if t.start_ts is not None else self.clock
                  for t in self.txns.values() if t.status == "active"]
        return min(active) if active else self.clock

    def vacuum(self):
        """Delete versions no active snapshot can see; forget finished non-concurrent txns."""
        horizon = self.horizon()
        removed = 0
        for key, chain in self.versions.items():
            committed_old = [v for v in chain if v.commit_ts is not None and v.commit_ts <= horizon]
            if len(committed_old) <= 1:
                continue
            keep_old = max(committed_old, key=lambda v: v.commit_ts)
            new_chain = [v for v in chain if v is keep_old or v.commit_ts is None
                         or v.commit_ts > horizon]
            removed += len(chain) - len(new_chain)
            self.versions[key] = new_chain
        done = [n for n, t in self.txns.items()
                if t.status == "aborted" or (t.status == "committed" and t.commit_ts <= horizon)]
        for n in done:
            del self.txns[n]
        gone = set(done)
        for key in list(self.readers):
            self.readers[key] -= gone
            if not self.readers[key]:
                del self.readers[key]
        self.range_readers = [r for r in self.range_readers if r[0] not in gone]
        self.stats["versions_vacuumed"] += removed
        return removed


def _demo():
    from scheduler import find_serial_order, run

    def doctor(me, other):
        def program():
            a = yield ("read", me)
            b = yield ("read", other)
            if a + b >= 2:
                yield ("write", me, 0)
        return program

    programs = {"T1": doctor("alice", "bob"), "T2": doctor("bob", "alice")}
    schedule = ["T1", "T1", "T2", "T2", "T1", "T2", "T1", "T2"]
    print("Write skew: two doctors on call, each goes off call if the other is still on.")
    for level in LEVELS:
        store = MVCCStore({"alice": 1, "bob": 1}, level=level)
        out = run(store, programs, schedule)
        order = find_serial_order(programs, {"alice": 1, "bob": 1}, out)
        verdict = f"serializable as {order}" if order is not None else "ANOMALY"
        print(f"  {level:22s} committed={out.committed!s:12s} aborted={list(out.aborted)!s:8s}"
              f" final={out.final}  -> {verdict}")

    store = MVCCStore({"x": 0}, level="SNAPSHOT")
    t_long = store.begin("long")
    store.execute(t_long, ("read", "x"))
    for i in range(5):
        t = store.begin(f"w{i}")
        store.execute(t, ("write", "x", i + 1))
        store.commit(t)
    print(f"\nVacuum: 5 updates of x while a long transaction holds an old snapshot -> "
          f"{store.version_count()} versions; vacuum removes {store.vacuum()}")
    store.commit(t_long)
    print(f"long transaction commits -> vacuum removes {store.vacuum()}, "
          f"{store.version_count()} version left: {store.versions['x']}")


if __name__ == "__main__":
    _demo()
