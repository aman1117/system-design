"""
Strict two-phase locking (2PL): a lock manager with shared/exclusive row locks, range locks
against phantoms, lock upgrades, a wait-for graph and deadlock detection, plus a
single-version store that uses it.

What it builds:
  * `LockManager`: S (shared) and X (exclusive) locks on keys, S range locks on [lo, hi)
    (the toy version of InnoDB next-key locks / SQL Server key-range locks), S -> X upgrades,
    and a wait-for graph: "T2 waits for T1" is an edge T2 -> T1. A cycle is a deadlock.
  * `TwoPLStore`: one value per key, updated in place with an undo log. Every read takes S,
    every write takes X, a scan takes a range lock, and nothing is released until commit or
    abort (the "strict" in strict 2PL). That discipline alone makes every history
    serializable: the lock point of each transaction orders it.
  * `short_read_locks=True` releases each S lock right after the read: lock-based READ
    COMMITTED (SQL Server's default without READ_COMMITTED_SNAPSHOT). Not two-phase any more,
    and the check shows it stops being serializable. `range_locks=False` (row locks only) lets
    phantoms through, and `locking=False` (no locks at all) allows dirty writes: both are
    negative controls in transactions_check.py.

Key idea: pessimistic concurrency. Conflicts make transactions *wait* instead of abort, readers
block writers and writers block readers, and the price of waiting in both directions is
deadlocks, which the database must detect and break by aborting a victim.

Run:
    python databases/twopl.py
"""
from __future__ import annotations

from scheduler import Aborted, Blocked, find_cycle, run

COMPATIBLE = {("S", "S"): True, ("S", "X"): False, ("X", "S"): False, ("X", "X"): False}


class LockManager:
    def __init__(self):
        self.held = {}
        self.ranges = []
        self.wait_for = {}
        self.stats = {"granted": 0, "waits": 0}

    def holders(self, key):
        return self.held.get(key, {})

    def acquire(self, tx, key, mode):
        """Grant `mode` ("S"/"X") on `key` to `tx`, or record wait_for[tx] = conflicting holders
        and raise Blocked(conflicts). Re-requests and X-held are no-ops; S -> X upgrades are
        allowed if no one else holds the key; an X inside another tx's range lock [lo, hi)
        conflicts (no phantoms). On grant, clear wait_for[tx]. README section 7; graded by
        transactions_check section 5 (compatibility, cycle, deadlock victim, range lock) and the
        2PL lines of sections 2-4 and 8."""
        current = self.holders(key).get(tx)
        if current == "X" or current == mode:
            return
        conflicts = {other for other, m in self.holders(key).items()
                     if other != tx and not COMPATIBLE[(m, mode)]}
        if mode == "X":
            conflicts |= {other for other, lo, hi in self.ranges
                          if other != tx and lo <= key < hi}
        if conflicts:
            self.wait_for[tx] = conflicts
            self.stats["waits"] += 1
            raise Blocked(conflicts)
        self.wait_for.pop(tx, None)
        self.held.setdefault(key, {})[tx] = mode
        self.stats["granted"] += 1

    def acquire_range(self, tx, lo, hi):
        conflicts = {other for key, owners in self.held.items() if lo <= key < hi
                     for other, m in owners.items() if other != tx and m == "X"}
        if conflicts:
            self.wait_for[tx] = conflicts
            self.stats["waits"] += 1
            raise Blocked(conflicts)
        self.wait_for.pop(tx, None)
        self.ranges.append((tx, lo, hi))
        self.stats["granted"] += 1

    def release(self, tx, key):
        owners = self.held.get(key)
        if owners and tx in owners:
            del owners[tx]
            if not owners:
                del self.held[key]

    def release_all(self, tx):
        for key in [k for k, owners in self.held.items() if tx in owners]:
            self.release(tx, key)
        self.ranges = [r for r in self.ranges if r[0] != tx]
        self.wait_for.pop(tx, None)

    def detect_deadlock(self):
        """A cycle in the wait-for graph, or None."""
        live = {t: {o for o in others if o in self.wait_for or self._holds_any(o)}
                for t, others in self.wait_for.items()}
        return find_cycle(live)

    def _holds_any(self, tx):
        return any(tx in owners for owners in self.held.values())


class TwoPLTxn:
    def __init__(self, name, seq):
        self.name = name
        self.seq = seq
        self.status = "active"
        self.undo = []

    def __repr__(self):
        return f"TwoPLTxn({self.name}, {self.status})"


class TwoPLStore:
    level = "2PL SERIALIZABLE"

    def __init__(self, initial=None, short_read_locks=False, range_locks=True, locking=True):
        self.data = dict(initial or {})
        self.locks = LockManager()
        self.short_read_locks = short_read_locks
        self.range_locks = range_locks
        self.locking = locking
        self.seq = 0
        self.txns = {}
        self.stats = {"commits": 0, "aborts": 0}
        if short_read_locks:
            self.level = "2PL READ COMMITTED"
        if not locking:
            self.level = "NO LOCKS"

    def _lock(self, tx, key, mode):
        if self.locking:
            self.locks.acquire(tx.name, key, mode)

    def begin(self, name):
        tx = TwoPLTxn(name, self.seq)
        self.seq += 1
        self.txns[name] = tx
        return tx

    def execute(self, tx, op):
        if tx.status != "active":
            raise Aborted("transaction is not active")
        kind, key = op[0], op[1]
        if kind == "read":
            self._lock(tx, key, "S")
            value = self.data.get(key)
            if self.short_read_locks and self.locks.holders(key).get(tx.name) == "S":
                self.locks.release(tx.name, key)
            return value
        if kind == "scan":
            lo, hi = op[1], op[2]
            if not self.locking:
                pass
            elif self.range_locks:
                self.locks.acquire_range(tx.name, lo, hi)
            else:
                for k in sorted(self.data):
                    if lo <= k < hi:
                        self._lock(tx, k, "S")
            result = tuple(sorted((k, v) for k, v in self.data.items()
                                  if lo <= k < hi and v is not None))
            if self.short_read_locks:
                self.locks.ranges = [r for r in self.locks.ranges if r[0] != tx.name]
            return result
        if kind in ("write", "increment", "read_for_update"):
            if kind == "read_for_update" and key not in self.data:
                return None
            self._lock(tx, key, "X")
            if kind == "read_for_update":
                return self.data.get(key)
            new = op[2] if kind == "write" else (self.data.get(key) or 0) + op[2]
            tx.undo.append((key, key in self.data, self.data.get(key)))
            self.data[key] = new
            return None if kind == "write" else new
        raise ValueError(f"unknown op {op}")

    def commit(self, tx):
        tx.status = "committed"
        self.locks.release_all(tx.name)
        self.stats["commits"] += 1

    def abort(self, tx, reason="abort"):
        if tx.status != "active":
            return
        for key, existed, old in reversed(tx.undo):
            if existed:
                self.data[key] = old
            else:
                self.data.pop(key, None)
        tx.status = "aborted"
        self.locks.release_all(tx.name)
        self.stats["aborts"] += 1

    def committed_state(self):
        """The data with every still-active transaction's in-place writes undone."""
        data = dict(self.data)
        for tx in self.txns.values():
            if tx.status == "active":
                for key, existed, old in reversed(tx.undo):
                    if existed:
                        data[key] = old
                    else:
                        data.pop(key, None)
        return {k: v for k, v in data.items() if v is not None}


def _demo():
    lm = LockManager()
    lm.acquire("T1", "x", "X")
    lm.acquire("T2", "y", "X")
    for tx, key in (("T1", "y"), ("T2", "x")):
        try:
            lm.acquire(tx, key, "X")
        except Blocked as b:
            print(f"{tx} requests X({key}) -> blocked by {sorted(b.holders)}")
    print("wait-for graph:", {t: sorted(o) for t, o in lm.wait_for.items()},
          "-> deadlock cycle", lm.detect_deadlock())

    def lost_update(name):
        def program():
            x = yield ("read", "x")
            yield ("write", "x", x + 1)
        return program

    programs = {"T1": lost_update("T1"), "T2": lost_update("T2")}
    out = run(TwoPLStore({"x": 0}), programs, ["T1", "T2", "T1", "T2", "T1", "T2"])
    print("\nRead-modify-write x += 1 twice under strict 2PL (both read x with S locks, then both")
    print("want to upgrade to X): the upgrade deadlock.")
    for e in out.trace:
        print(f"  {e['txn']}: {e['op']!s:22s} {e['kind']:8s} {e['result'] if e['result'] is not None else ''}")
    print(f"  final {out.final}, committed {out.committed}, aborted {out.aborted}")


if __name__ == "__main__":
    _demo()
