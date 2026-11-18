"""
Contention simulator: throughput, abort rate, waiting and correctness of 2PL vs snapshot
isolation vs SSI vs READ COMMITTED as the number of hot rows shrinks.

What it builds: a closed-loop, tick-based simulation. `clients` sessions each run transactions
back to back on the same engine (the real MVCCStore / TwoPLStore of this folder). Every tick,
every session that is not backing off executes one statement; a statement that hits a lock
waits (the tick is lost); a deadlock is broken by aborting the youngest transaction in the
cycle; an aborted transaction is retried after a random backoff of 1-4 ticks.

Half of the transactions are read-only reports (read 6 random rows), half are updates that do a
read-modify-write of 2 distinct rows (`v = read(k); write(k, v + 1)`). Because each committed
update adds exactly 2 to the sum of all rows, the final sum tells you how many increments were
LOST: zero for every serializable engine, and positive for READ COMMITTED.

Key idea: pessimistic (2PL) and optimistic/multi-version (SI, SSI) concurrency fail differently
under contention. 2PL makes transactions wait (readers block writers, upgrades deadlock); SI and
SSI never block readers but abort writers that lose a race. Neither is free; READ COMMITTED is
the fastest because it silently gives wrong answers.

Run:
    python databases/contention.py
"""
from __future__ import annotations

import random

from mvcc import MVCCStore
from scheduler import Aborted, Blocked, find_cycle
from twopl import TwoPLStore

ENGINES = {
    "2PL": lambda init: TwoPLStore(init),
    "SI": lambda init: MVCCStore(init, "SNAPSHOT"),
    "SSI": lambda init: MVCCStore(init, "SERIALIZABLE"),
    "RC": lambda init: MVCCStore(init, "READ COMMITTED"),
}


def make_program(rng, keys, read_only_frac=0.5, n_reads=6, n_rmw=2, rmw="plain"):
    """Return (generator function, number of increments it commits)."""
    if rng.random() < read_only_frac:
        ks = rng.sample(keys, min(n_reads, len(keys)))

        def report():
            for k in ks:
                yield ("read", k)
        return report, 0
    ks = rng.sample(keys, n_rmw)
    read_op = "read" if rmw == "plain" else "read_for_update"

    def update():
        for k in ks:
            v = yield (read_op, k)
            yield ("write", k, v + 1)
    return update, n_rmw


class _Client:
    def __init__(self, cid):
        self.cid = cid
        self.program = None
        self.increments = 0
        self.gen = None
        self.tx = None
        self.op = None
        self.result = None
        self.started = False
        self.backoff_until = 0
        self.blocked_on = set()
        self.seq = -1

    def restart(self, store, name, seq):
        self.gen = self.program()
        self.tx = store.begin(name)
        self.op, self.result, self.started = None, None, False
        self.blocked_on = set()
        self.seq = seq


def simulate(engine, n_keys, clients=8, ticks=2000, seed=0, read_only_frac=0.5, rmw="plain",
             vacuum_every=25, long_txn=None):
    """Run the closed-loop workload and return a dict of measurements."""
    rng = random.Random(seed)
    keys = [f"k{i:04d}" for i in range(n_keys)]
    store = ENGINES[engine]({k: 0 for k in keys}) if isinstance(engine, str) else engine(
        {k: 0 for k in keys})
    sessions = [_Client(i) for i in range(clients)]
    m = {"commits": 0, "update_commits": 0, "aborts": 0, "deadlocks": 0, "blocked_ticks": 0,
         "busy_ticks": 0, "increments": 0, "versions": []}
    seq = [0]
    long_tx = None

    def new_txn(c):
        c.program, c.increments = make_program(rng, keys, read_only_frac, rmw=rmw)
        seq[0] += 1
        c.restart(store, f"c{c.cid}#{seq[0]}", seq[0])

    def abort_client(c, tick):
        m["aborts"] += 1
        c.backoff_until = tick + rng.randint(1, 4)
        seq[0] += 1
        c.seq = seq[0]
        c.tx = None
        c.blocked_on = set()

    for tick in range(ticks):
        if long_txn and tick == long_txn[0]:
            long_tx = store.begin("long-report")
            store.execute(long_tx, ("read", keys[0]))
        if long_txn and tick == long_txn[1] and long_tx is not None:
            store.commit(long_tx)
            long_tx = None
        start = tick % clients
        for c in sessions[start:] + sessions[:start]:
            if tick < c.backoff_until:
                continue
            if c.gen is None:
                new_txn(c)
            elif c.tx is None:
                c.restart(store, f"c{c.cid}#{c.seq}", c.seq)  # retry the same transaction
            m["busy_ticks"] += 1
            if c.op is None:
                try:
                    c.op = c.gen.send(c.result) if c.started else next(c.gen)
                    c.started = True
                except StopIteration:
                    c.op = ("commit",)
            try:
                if c.op[0] == "commit":
                    store.commit(c.tx)
                    m["commits"] += 1
                    if c.increments:
                        m["update_commits"] += 1
                        m["increments"] += c.increments
                    c.gen = None
                    c.blocked_on = set()
                    continue
                c.result = store.execute(c.tx, c.op)
                c.op = None
                c.blocked_on = set()
            except Blocked as b:
                c.blocked_on = b.holders
                m["blocked_ticks"] += 1
            except Aborted:
                abort_client(c, tick)
        waits = {c.tx.name: c.blocked_on for c in sessions if c.tx is not None and c.blocked_on}
        cycle = find_cycle(waits)
        while cycle:
            victim = max((c for c in sessions if c.tx is not None and c.tx.name in cycle),
                         key=lambda c: c.seq)
            store.abort(victim.tx, "deadlock")
            m["deadlocks"] += 1
            abort_client(victim, tick)
            waits = {c.tx.name: c.blocked_on for c in sessions
                     if c.tx is not None and c.blocked_on}
            cycle = find_cycle(waits)
        if vacuum_every and hasattr(store, "vacuum") and tick % vacuum_every == 0:
            store.vacuum()
        if hasattr(store, "version_count"):
            m["versions"].append(store.version_count())
    final = store.committed_state()
    m["final_sum"] = sum(final.values())
    m["lost_increments"] = m["increments"] - m["final_sum"]
    m["throughput"] = 1000.0 * m["commits"] / ticks
    m["abort_rate"] = m["aborts"] / max(1, m["aborts"] + m["commits"])
    m["blocked_frac"] = m["blocked_ticks"] / max(1, m["busy_ticks"])
    return m


def sweep(engines=("2PL", "SI", "SSI", "RC"), hot=(1000, 200, 50, 20, 10, 5), **kw):
    return {e: [simulate(e, n, **kw) for n in hot] for e in engines}


def main():
    hot = (1000, 200, 50, 20, 10, 5)
    print("8 clients, 2,000 ticks, 50% read-only (6 reads) / 50% update (2 read-modify-writes)")
    print(f"{'engine':6s} {'rows':>5s} {'commits/1k ticks':>17s} {'abort %':>8s} "
          f"{'blocked %':>10s} {'deadlocks':>10s} {'lost incr.':>11s}")
    res = sweep(hot=hot)
    for e, runs in res.items():
        for n, m in zip(hot, runs):
            print(f"{e:6s} {n:5d} {m['throughput']:17.1f} {100 * m['abort_rate']:8.1f} "
                  f"{100 * m['blocked_frac']:10.1f} {m['deadlocks']:10d} {m['lost_increments']:11d}")
    m = simulate("RC", 20, rmw="for_update")
    print(f"\nRC with SELECT ... FOR UPDATE, 20 rows: {m['throughput']:.1f} commits/1k ticks, "
          f"lost increments {m['lost_increments']}")


if __name__ == "__main__":
    main()
