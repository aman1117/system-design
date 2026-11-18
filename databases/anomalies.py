"""
Every classic concurrency anomaly as a scripted interleaving, run under every isolation level.

What it builds: each anomaly is two or three tiny transactions (Python generators, see
scheduler.py) plus one exact interleaving of their statements. `matrix()` runs every anomaly on
every engine: READ UNCOMMITTED, READ COMMITTED, InnoDB-style REPEATABLE READ, snapshot isolation
(PostgreSQL REPEATABLE READ), SSI (PostgreSQL SERIALIZABLE) and strict two-phase locking
(InnoDB SERIALIZABLE / SQL Server SERIALIZABLE are lock-based like this). The verdict for each
cell is decided by the brute-force oracle, not by a rule of thumb: ANOMALY if no serial order of
the committed transactions reproduces what happened, otherwise *how* the engine prevented it:

  wait   a lock made one transaction wait until the other finished
  abort  the engine aborted a transaction (serialization failure or deadlock victim);
         the application must retry it
  ok     nothing was needed: the snapshot simply never showed the conflicting data

Key idea: isolation levels are defined by the anomalies they allow (Berenson et al. 1995,
"A Critique of ANSI SQL Isolation Levels"), and the ANSI names do not mean the same thing in
every database. Run the interleaving instead of trusting the name.

Run:
    python databases/anomalies.py
"""
from __future__ import annotations

from mvcc import MVCCStore
from scheduler import find_serial_order, run
from twopl import TwoPLStore

ENGINES = [
    ("RU", "READ UNCOMMITTED", lambda init: MVCCStore(init, "READ UNCOMMITTED")),
    ("RC", "READ COMMITTED", lambda init: MVCCStore(init, "READ COMMITTED")),
    ("MySQL RR", "InnoDB REPEATABLE READ", lambda init: MVCCStore(init, "MYSQL REPEATABLE READ")),
    ("SI", "snapshot isolation = PostgreSQL REPEATABLE READ",
     lambda init: MVCCStore(init, "SNAPSHOT")),
    ("SSI", "PostgreSQL SERIALIZABLE (SSI)", lambda init: MVCCStore(init, "SERIALIZABLE")),
    ("2PL", "strict two-phase locking with range locks", lambda init: TwoPLStore(init)),
]
COLUMNS = [e[0] for e in ENGINES]


def _doctor(me, other, locking=False):
    read = "read_for_update" if locking else "read"

    def program():
        a = yield (read, me)
        b = yield (read, other)
        if a + b >= 2:
            yield ("write", me, 0)
    return program


def _booking(slot, lock_room=None, bump_room=False):
    def program():
        if lock_room:
            yield ("read_for_update", lock_room)
            if bump_room:
                yield ("increment", lock_room, 1)
        taken = yield ("scan", "r1:0900", "r1:1100")
        if not taken:
            yield ("write", slot, "booked")
    return program


def _rmw(key, delta):
    def program():
        v = yield ("read", key)
        yield ("write", key, v + delta)
    return program


def _transfer():
    x = yield ("read", "x")
    y = yield ("read", "y")
    yield ("write", "x", x - 10)
    yield ("write", "y", y + 10)


def _sum_xy():
    yield ("read", "x")
    yield ("read", "y")


def _dirty_writer(value):
    def program():
        yield ("write", "x", value)
        yield ("write", "y", value)
    return program


def _abort_after_write():
    yield ("write", "x", 100)
    yield ("abort",)


def _read_x():
    yield ("read", "x")


def _read_x_twice():
    yield ("read", "x")
    yield ("read", "x")


def _write_x(value):
    def program():
        yield ("write", "x", value)
    return program


def _scan_twice():
    yield ("scan", "b", "c")
    yield ("scan", "b", "c")


def _insert_b5():
    yield ("write", "b5", 1)


def _increment_x():
    yield ("increment", "x", 1)


def _deposit():
    y = yield ("read", "Y")
    yield ("write", "Y", y + 20)


def _withdraw():
    x = yield ("read", "X")
    y = yield ("read", "Y")
    yield ("write", "X", x - 11 if x + y < 10 else x - 10)


def _report():
    yield ("read", "X")
    yield ("read", "Y")


ROOM = {"r1:1400": "carol", "room1": 0}

ANOMALIES = [
    dict(key="dirty_write", title="Dirty write (P0)",
         story="T2 overwrites x while T1's write of x is uncommitted; final x, y disagree",
         initial={"x": 0, "y": 0},
         programs={"T1": _dirty_writer(1), "T2": _dirty_writer(2)},
         schedule=["T1", "T2", "T2", "T2", "T1", "T1"], allowed=set()),
    dict(key="dirty_read", title="Dirty read (P1)",
         story="T2 reads x=100 written by T1, which then aborts",
         initial={"x": 0}, programs={"T1": _abort_after_write, "T2": _read_x},
         schedule=["T1", "T2", "T2", "T1"], allowed={"RU"}),
    dict(key="non_repeatable", title="Non-repeatable read (P2)",
         story="T1 reads x twice; T2 commits a new x in between",
         initial={"x": 0}, programs={"T1": _read_x_twice, "T2": _write_x(1)},
         schedule=["T1", "T2", "T2", "T1", "T1"], allowed={"RU", "RC"}),
    dict(key="phantom", title="Phantom read (P3)",
         story="T1 scans keys in [b, c) twice; T2 inserts b5 in between",
         initial={"a": 1, "b1": 1}, programs={"T1": _scan_twice, "T2": _insert_b5},
         schedule=["T1", "T2", "T2", "T1", "T1"], allowed={"RU", "RC"}),
    dict(key="lost_update", title="Lost update (P4)",
         story="both read x=0 and write x+1; one increment disappears",
         initial={"x": 0}, programs={"T1": _rmw("x", 1), "T2": _rmw("x", 1)},
         schedule=["T1", "T2", "T1", "T1", "T2", "T2"], allowed={"RU", "RC", "MySQL RR"}),
    dict(key="atomic_increment", title="Lost update, fixed: UPDATE x = x + 1",
         story="the same two increments as one atomic statement each",
         initial={"x": 0}, programs={"T1": _increment_x, "T2": _increment_x},
         schedule=["T1", "T2", "T1", "T2"], allowed=set()),
    dict(key="read_skew", title="Read skew (A5A)",
         story="T1 reads x before and y after T2 moves 10 from x to y: sees 110",
         initial={"x": 50, "y": 50}, programs={"T1": _sum_xy, "T2": _transfer},
         schedule=["T1", "T2", "T2", "T2", "T2", "T2", "T1", "T1"], allowed={"RU", "RC"}),
    dict(key="write_skew", title="Write skew (A5B)",
         story="two doctors both see 2 on call and both go off call",
         initial={"alice": 1, "bob": 1},
         programs={"T1": _doctor("alice", "bob"), "T2": _doctor("bob", "alice")},
         schedule=["T1", "T1", "T2", "T2", "T1", "T2", "T1", "T2"],
         allowed={"RU", "RC", "MySQL RR", "SI"}),
    dict(key="phantom_skew", title="Write skew via phantom (double booking)",
         story="both scan 09:00-11:00, see it free, insert different rows",
         initial=dict(ROOM),
         programs={"T1": _booking("r1:0900"), "T2": _booking("r1:0930")},
         schedule=["T1", "T2", "T1", "T2", "T1", "T2"], allowed={"RU", "RC", "MySQL RR", "SI"}),
    dict(key="read_only", title="Read-only anomaly (Fekete 2004)",
         story="a read-only report sees a deposit whose effect the withdrawal did not",
         initial={"X": 0, "Y": 0},
         programs={"T1": _deposit, "T2": _withdraw, "T3": _report},
         schedule=["T2", "T2", "T1", "T1", "T1", "T3", "T3", "T3", "T2", "T2"],
         allowed={"RU", "RC", "MySQL RR", "SI"}),
    dict(key="skew_for_update", title="Write skew, fixed: SELECT ... FOR UPDATE",
         story="the doctors lock both rows before reading them",
         initial={"alice": 1, "bob": 1},
         programs={"T1": _doctor("alice", "bob", True), "T2": _doctor("bob", "alice", True)},
         schedule=["T1", "T1", "T2", "T2", "T1", "T2", "T1", "T2"], allowed=set()),
    dict(key="booking_lock_row", title="Double booking + FOR UPDATE on the room row",
         story="materialize the conflict: lock room1 first, then scan and insert",
         initial=dict(ROOM),
         programs={"T1": _booking("r1:0900", "room1"), "T2": _booking("r1:0930", "room1")},
         schedule=["T1", "T2", "T1", "T2", "T1", "T2", "T1", "T2"], allowed={"SI"}),
    dict(key="booking_bump_row", title="... + FOR UPDATE and UPDATE the room row",
         story="lock room1 and also write it, so snapshot levels see a write-write conflict",
         initial=dict(ROOM),
         programs={"T1": _booking("r1:0900", "room1", True),
                   "T2": _booking("r1:0930", "room1", True)},
         schedule=["T1", "T2", "T1", "T2", "T1", "T2", "T1", "T2", "T1", "T2"], allowed=set()),
]


def run_case(anomaly, factory):
    """Run one anomaly script on a fresh engine; return (verdict, outcome)."""
    engine = factory(dict(anomaly["initial"]))
    out = run(engine, anomaly["programs"], anomaly["schedule"])
    order = find_serial_order(anomaly["programs"], anomaly["initial"], out)
    if order is None:
        return "ANOMALY", out
    if any(r != "user abort" for r in out.aborted.values()):
        return "abort", out
    if any(e["kind"] == "blocked" for e in out.trace):
        return "wait", out
    return "ok", out


def matrix():
    """{anomaly key: {column: verdict}} for every anomaly and engine."""
    return {a["key"]: {label: run_case(a, factory)[0] for label, _, factory in ENGINES}
            for a in ANOMALIES}


def documented():
    """The expected table: ANOMALY where the level is documented to allow it."""
    return {a["key"]: {c: c in a["allowed"] for c in COLUMNS} for a in ANOMALIES}


def main():
    m = matrix()
    width = max(len(a["title"]) for a in ANOMALIES)
    print(f"{'':{width}s} " + " ".join(f"{c:>9s}" for c in COLUMNS))
    for a in ANOMALIES:
        cells = " ".join(f"{m[a['key']][c]:>9s}" for c in COLUMNS)
        print(f"{a['title']:{width}s} {cells}")
    print("\nANOMALY = no serial order reproduces the result; wait = a lock serialized them;")
    print("abort = the engine aborted one (retry needed); ok = the snapshot hid the conflict.")
    for label, desc, _ in ENGINES:
        print(f"  {label:9s} {desc}")
    nolock = TwoPLStore
    a = ANOMALIES[0]
    verdict, out = run_case(a, lambda init: nolock(init, locking=False))
    print(f"\nNegative control, dirty write with NO locks at all: {verdict}, final {out.final}")


if __name__ == "__main__":
    main()
