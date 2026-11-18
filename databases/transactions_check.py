"""
Correctness checks for transactions and isolation in databases/: every engine is compared with
the brute-force serializability oracle over scripted and randomized interleavings.

  1. the oracle itself: serial schedules are serializable on every engine; a lost update is not
  2. the anomaly x isolation-level table measured by anomalies.py == the documented table
     (Berenson et al. 1995, PostgreSQL and MySQL manuals), column by column
  3. random concurrent histories: SSI and strict 2PL are always serializable; snapshot
     isolation reads always come from one consistent snapshot (no dirty, non-repeatable or
     skewed reads) yet some histories are NOT serializable (write skew exists); READ
     COMMITTED is worse; lock-based READ COMMITTED (short read locks) is not serializable
  4. lost updates: first-updater-wins and 2PL keep every increment; READ COMMITTED loses some
  5. the 2PL lock manager: compatibility matrix, deadlock cycle detection, youngest victim
  6. MVCC vacuum never removes a version an active snapshot can see, and reclaims the rest
  7. negative controls: dirty read at READ UNCOMMITTED, dirty write without locks, SSI without
     predicate (range) tracking lets the double booking through
  8. contention: SI beats 2PL throughput on a read-heavy hot-spot workload; 2PL deadlocks more

Run:
    python databases/transactions_check.py
"""
from __future__ import annotations

import random
import time

from anomalies import ANOMALIES, COLUMNS, documented, matrix, run_case
from contention import simulate
from mvcc import MVCCStore
from scheduler import (INITIAL, KEYS, Aborted, Blocked, Outcome, count_statements, find_cycle,
                       find_serial_order, random_history, run, serial_apply)
from twopl import COMPATIBLE, LockManager, TwoPLStore

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


ENGINES = {
    "READ COMMITTED": lambda init: MVCCStore(init, "READ COMMITTED"),
    "SNAPSHOT": lambda init: MVCCStore(init, "SNAPSHOT"),
    "SERIALIZABLE (SSI)": lambda init: MVCCStore(init, "SERIALIZABLE"),
    "2PL": lambda init: TwoPLStore(init),
    "2PL short read locks": lambda init: TwoPLStore(init, short_read_locks=True),
}
def check_oracle():
    print("\n1. The serializability oracle")
    rng = random.Random(7)
    bad, aborts, total = 0, 0, 0
    for _ in range(40):
        programs, _ = random_history(rng, 3)
        serial = []
        for name, prog in programs.items():
            serial += [name] * count_statements(prog)
        for label, factory in ENGINES.items():
            out = run(factory(dict(INITIAL)), programs, serial)
            total += 1
            aborts += len(out.aborted)
            if find_serial_order(programs, INITIAL, out) is None:
                bad += 1
    report("serial schedules are serializable on every engine, with no aborts",
           bad == 0 and aborts == 0, f"{total} runs, {bad} anomalies, {aborts} aborts")

    def inc():
        x = yield ("read", "x")
        yield ("write", "x", x + 1)
    fake = Outcome()
    fake.committed, fake.reads, fake.final = ["T1", "T2"], {"T1": [0], "T2": [0]}, {"x": 1}
    found = find_serial_order({"T1": inc, "T2": inc}, {"x": 0}, fake)
    report("oracle rejects a lost update (both read 0, final 1)", found is None,
           "no serial order of 2 increments ends at 1")


def check_matrix():
    print("\n2. Anomaly x isolation level: measured == documented")
    measured, expected = matrix(), documented()
    for col in COLUMNS:
        seen = [a["key"] for a in ANOMALIES if measured[a["key"]][col] == "ANOMALY"]
        want = [a["key"] for a in ANOMALIES if expected[a["key"]][col]]
        report(f"{col:8s} allows exactly the documented anomalies", seen == want,
               f"{len(seen)}/{len(ANOMALIES)}: {', '.join(seen) or 'none'}")


def snapshot_reads_ok(store, programs, out, initial):
    """Every committed SI transaction's reads == running it alone on the state as of its
    snapshot (committed writes with commit_ts <= start_ts, in commit order)."""
    commits = sorted((t.commit_ts, n) for n, t in store.txns.items() if t.status == "committed")
    for name in out.committed:
        tx = store.txns[name]
        state = dict(initial)
        for ts, other in commits:
            if ts <= tx.start_ts:
                for key, chain in store.versions.items():
                    for v in chain:
                        if v.creator == other:
                            state[key] = v.value
        gen, got = programs[name](), []
        try:
            op = next(gen)
            while True:
                result = serial_apply(state, op)
                if op[0] in ("read", "scan", "increment", "read_for_update"):
                    got.append(result)
                op = gen.send(result)
        except StopIteration:
            pass
        if got != out.reads[name]:
            return False
    return True


def check_random_histories():
    print("\n3. Random concurrent histories (3-4 transactions, 2-4 statements each)")
    rng = random.Random(2024)
    histories = [random_history(rng, rng.choice((3, 4))) for _ in range(250)]
    stats = {}
    per_history = {}
    snapshot_violations = 0
    for label, factory in ENGINES.items():
        bad = aborted = txns = 0
        for i, (programs, tokens) in enumerate(histories):
            store = factory(dict(INITIAL))
            out = run(store, programs, tokens)
            txns += len(programs)
            aborted += len(out.aborted)
            serializable = find_serial_order(programs, INITIAL, out) is not None
            bad += not serializable
            per_history[(label, i)] = (serializable, len(out.aborted))
            if label == "SNAPSHOT" and not snapshot_reads_ok(store, programs, out, INITIAL):
                snapshot_violations += 1
        stats[label] = (bad, aborted, txns)
    n = len(histories)
    for label in ("SERIALIZABLE (SSI)", "2PL"):
        bad, aborted, txns = stats[label]
        report(f"{label}: every history serializable", bad == 0,
               f"{n} histories, {bad} anomalies, {aborted}/{txns} txns aborted")
    report("SNAPSHOT: every committed txn read one consistent snapshot", snapshot_violations == 0,
           f"{n} histories, {snapshot_violations} violations")
    si_bad, si_ab, txns = stats["SNAPSHOT"]
    report("SNAPSHOT: yet some histories are not serializable (write skew exists)", si_bad > 0,
           f"{si_bad}/{n} histories, {si_ab}/{txns} txns aborted")
    rc_bad = stats["READ COMMITTED"][0]
    report("READ COMMITTED: more anomalies than SNAPSHOT", rc_bad > si_bad,
           f"{rc_bad}/{n} vs {si_bad}/{n}")
    s_bad = stats["2PL short read locks"][0]
    report("negative control: 2PL with short read locks is not serializable", s_bad > 0,
           f"{s_bad}/{n} histories")
    ssi_ab, si_ab2 = stats["SERIALIZABLE (SSI)"][1], stats["SNAPSHOT"][1]
    false_pos = sum(1 for i in range(n)
                    if per_history[("SNAPSHOT", i)][0]
                    and per_history[("SERIALIZABLE (SSI)", i)][1]
                    > per_history[("SNAPSHOT", i)][1])
    report("SSI pays with extra aborts, some of them false positives",
           ssi_ab > si_ab2 and false_pos > 0,
           f"{ssi_ab} vs {si_ab2} aborted txns; {false_pos} histories where SI was already "
           f"serializable but SSI aborted more")


def check_lost_updates():
    print("\n4. Lost updates under contention (8 clients, 10 hot rows, 1,500 ticks)")
    for engine in ("SI", "SSI", "2PL"):
        m = simulate(engine, 10, ticks=1500, seed=5)
        report(f"{engine:4s} keeps every committed increment", m["lost_increments"] == 0,
               f"{m['increments']} increments, final sum {m['final_sum']}, "
               f"abort rate {m['abort_rate']:.1%}")
    m = simulate("RC", 10, ticks=1500, seed=5)
    report("negative control: READ COMMITTED read-modify-write loses increments",
           m["lost_increments"] > 0,
           f"lost {m['lost_increments']} of {m['increments']} ({m['lost_increments'] / max(1, m['increments']):.0%})")
    m = simulate("RC", 10, ticks=1500, seed=5, rmw="for_update")
    report("READ COMMITTED + SELECT FOR UPDATE loses none", m["lost_increments"] == 0,
           f"{m['increments']} increments")


def check_locks():
    print("\n5. 2PL lock manager")
    ok = True
    for held in ("S", "X"):
        for want in ("S", "X"):
            lm = LockManager()
            lm.acquire("T1", "k", held)
            try:
                lm.acquire("T2", "k", want)
                granted = True
            except Blocked:
                granted = False
            ok &= granted == COMPATIBLE[(held, want)] == (held == want == "S")
    report("compatibility: only S+S is granted together", ok, "4 combinations")
    lm = LockManager()
    for t, k in (("T1", "x"), ("T2", "y"), ("T3", "z")):
        lm.acquire(t, k, "X")
    for t, k in (("T1", "y"), ("T2", "z"), ("T3", "x")):
        try:
            lm.acquire(t, k, "X")
        except Blocked:
            pass
    cycle = lm.detect_deadlock()
    report("3-transaction wait-for cycle detected", cycle is not None and len(cycle) == 3,
           f"cycle {cycle}")
    victims_ok, sizes = True, []
    for n in range(2, 7):
        def make(a, b):
            def p():
                yield ("write", a, 1)
                yield ("write", b, 2)
            return p
        programs = {f"T{i + 1}": make(f"k{i}", f"k{(i + 1) % n}") for i in range(n)}
        names = list(programs)
        out = run(TwoPLStore({}), programs, names + names)
        victims_ok &= (out.aborted == {names[-1]: "deadlock"}
                       and sorted(out.committed) == sorted(names[:-1]))
        sizes.append(n)
    report("deadlock broken by aborting the youngest; the others commit", victims_ok,
           f"wait-for cycles of {sizes[0]}-{sizes[-1]} transactions")
    lm = LockManager()
    lm.acquire_range("T1", "b", "c")
    try:
        lm.acquire("T2", "b5", "X")
        phantom_blocked = False
    except Blocked:
        phantom_blocked = True
    report("range lock blocks an insert into the scanned range (no phantoms)", phantom_blocked,
           "S range [b, c) vs X(b5)")


def check_vacuum():
    print("\n6. MVCC vacuum")
    rng = random.Random(11)
    store = MVCCStore({k: 0 for k in KEYS}, "SNAPSHOT")
    active, n, mismatches, removed = [], 0, 0, 0
    for step in range(600):
        r = rng.random()
        if r < 0.25 or not active:
            n += 1
            tx = store.begin(f"t{n}")
            store.execute(tx, ("read", rng.choice(KEYS)))
            active.append(tx)
        elif r < 0.6:
            tx = rng.choice(active)
            try:
                store.execute(tx, ("write", rng.choice(KEYS), step))
            except (Blocked, Aborted):
                pass
        elif r < 0.85:
            tx = active.pop(rng.randrange(len(active)))
            if tx.status == "active":
                store.commit(tx)
        else:
            before = {(t.name, k): store._value(store.visible(t, k))
                      for t in active if t.status == "active" for k in KEYS}
            removed += store.vacuum()
            after = {(t.name, k): store._value(store.visible(t, k))
                     for t in active if t.status == "active" for k in KEYS}
            mismatches += before != after
        active = [t for t in active if t.status == "active"]
    report("vacuum never changes what an active snapshot sees", mismatches == 0,
           f"600 random steps, {removed} versions reclaimed while transactions were open")
    for tx in active:
        store.commit(tx)
    store.vacuum()
    per_key = [len(store.versions[k]) for k in KEYS]
    report("after all transactions end, one version per row remains", per_key == [1] * 4,
           f"versions per key {per_key}")
    m_long = simulate("SI", 50, ticks=1200, long_txn=(100, 1100), seed=4)
    m_none = simulate("SI", 50, ticks=1200, seed=4)
    peak_long, peak_none = max(m_long["versions"]), max(m_none["versions"])
    report("a long-running snapshot blocks vacuum (version bloat)", peak_long > 5 * peak_none,
           f"peak versions {peak_long:,} with a 1,000-tick open snapshot vs {peak_none:,}")


def check_negative_controls():
    print("\n7. Negative controls")
    by_key = {a["key"]: a for a in ANOMALIES}
    verdict, out = run_case(by_key["dirty_read"], lambda i: MVCCStore(i, "READ UNCOMMITTED"))
    report("READ UNCOMMITTED shows the dirty read", verdict == "ANOMALY",
           f"T2 read {out.reads['T2']} from a transaction that aborted")
    verdict, out = run_case(by_key["dirty_write"], lambda i: TwoPLStore(i, locking=False))
    report("no write locks: dirty write leaves x and y inconsistent", verdict == "ANOMALY",
           f"final {out.final}")
    verdict, out = run_case(by_key["phantom_skew"],
                            lambda i: MVCCStore(i, "SERIALIZABLE", track_ranges=False))
    report("SSI without predicate (range) tracking misses the double booking",
           verdict == "ANOMALY", f"committed {out.committed}, final has "
           f"{sum(1 for k in out.final if k.startswith('r1:09'))} bookings in 09-11")
    verdict, out = run_case(by_key["phantom_skew"], lambda i: TwoPLStore(i, range_locks=False))
    report("2PL with row locks only (no range locks) misses it too", verdict == "ANOMALY",
           f"committed {out.committed}")


def check_contention():
    print("\n8. Contention: pessimistic vs multi-version (8 clients, 20 hot rows)")
    r = {e: simulate(e, 20, ticks=1500, seed=9) for e in ("2PL", "SI", "SSI")}
    report("SI commits more than 2PL on a read-heavy hot spot",
           r["SI"]["throughput"] > r["2PL"]["throughput"],
           f"{r['SI']['throughput']:.0f} vs {r['2PL']['throughput']:.0f} commits/1k ticks")
    report("2PL spends more time blocked and deadlocks more",
           r["2PL"]["blocked_frac"] > r["SI"]["blocked_frac"]
           and r["2PL"]["deadlocks"] > r["SI"]["deadlocks"],
           f"blocked {r['2PL']['blocked_frac']:.0%} vs {r['SI']['blocked_frac']:.0%}, "
           f"deadlocks {r['2PL']['deadlocks']} vs {r['SI']['deadlocks']}")
    cyc = find_cycle({"a": {"b"}, "b": {"a"}, "c": {"a"}})
    report("find_cycle ignores a waiter that is not on the cycle", sorted(cyc) == ["a", "b"],
           f"cycle {cyc}")


def main():
    t0 = time.time()
    check_oracle()
    check_matrix()
    check_random_histories()
    check_lost_updates()
    check_locks()
    check_vacuum()
    check_negative_controls()
    check_contention()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Transactions check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
