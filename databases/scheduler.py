"""
The interleaving executor and the serializability oracle shared by every engine in this folder.

What it builds:
  * A transaction is a Python generator. It yields operations such as ("read", "x") or
    ("write", "x", 5) and receives each result back, exactly like application code that sends
    one SQL statement at a time and looks at the answer before deciding the next one.
  * `run(engine, programs, schedule)` interleaves several such transactions in the order given
    by `schedule` (a list of transaction names, one name = "this transaction does its next
    statement"). If a statement has to wait for a lock, the engine raises `Blocked` and the
    transaction simply waits, like a real session stuck on a row lock; if two transactions wait
    for each other, `run` finds the cycle in the wait-for graph and aborts the youngest.
  * `find_serial_order(...)` is the brute-force oracle: it re-runs the committed transactions
    one after another in every possible order and asks "does some serial order produce exactly
    the reads every transaction saw and the final state the database ended in?". If none does,
    the interleaving had an anomaly. That one question is the definition of serializability.

Key idea: an isolation level is a promise about which interleavings can produce results that no
serial execution could. Instead of memorizing tables, run the interleaving and ask the oracle.

Run:
    python databases/scheduler.py
"""
from __future__ import annotations

import itertools


class Blocked(Exception):
    """The operation must wait for the transactions named in `holders` to finish."""

    def __init__(self, holders):
        super().__init__(f"waiting for {sorted(holders, key=str)}")
        self.holders = set(holders)


class Aborted(Exception):
    """The engine aborted the transaction (serialization failure, deadlock victim, ...)."""

    def __init__(self, reason):
        super().__init__(reason)
        self.reason = reason


READ_OPS = ("read", "scan", "increment", "read_for_update")


def find_cycle(waits):
    """Return one cycle (list of nodes, in edge order) in the directed graph {node: set(succ)},
    or None. Recursive DFS with white/grey/black colouring, visiting nodes and successors
    in sorted(key=str) order so the result is deterministic; nodes off the cycle are excluded.
    README section 7 (deadlock detection); graded by transactions_check "3-transaction wait-for
    cycle detected", "deadlock broken by aborting the youngest" and "find_cycle ignores a
    waiter that is not on the cycle"."""
    color = {}
    stack = []

    def dfs(node):
        color[node] = 1
        stack.append(node)
        for nxt in sorted(waits.get(node, ()), key=str):
            if color.get(nxt) == 1:
                return stack[stack.index(nxt):]
            if color.get(nxt) is None and nxt in waits:
                found = dfs(nxt)
                if found:
                    return found
        color[node] = 2
        stack.pop()
        return None

    for start in sorted(waits, key=str):
        if color.get(start) is None:
            found = dfs(start)
            if found:
                return found
    return None


class _Session:
    def __init__(self, name, gen):
        self.name = name
        self.gen = gen
        self.tx = None
        self.op = None
        self.result = None
        self.started = False
        self.tokens = 0
        self.status = "new"
        self.reason = ""
        self.blocked_on = set()
        self.reads = []
        self.begin_index = -1


class Outcome:
    """What happened: who committed (in commit order), who aborted and why, what each
    transaction read, the final committed state, and a step-by-step trace."""

    def __init__(self):
        self.committed = []
        self.aborted = {}
        self.reads = {}
        self.final = {}
        self.trace = []

    def __repr__(self):
        return (f"Outcome(committed={self.committed}, aborted={self.aborted}, "
                f"final={self.final})")


def run(engine, programs, schedule, on_step=None):
    """Interleave `programs` ({name: zero-argument generator function}) on `engine`.

    `schedule` lists transaction names; each occurrence lets that transaction perform its next
    operation (the commit counts as an operation). Transactions still unfinished when the
    schedule runs out are driven to completion round-robin. `on_step(event)` is called after
    every event with a dict {"txn", "op", "kind", "result"}; kind is ok/blocked/aborted/commit.
    """
    sessions = {name: _Session(name, programs[name]()) for name in programs}
    begun = []
    out = Outcome()

    def emit(s, kind, result=None):
        event = {"txn": s.name, "op": s.op, "kind": kind, "result": result}
        out.trace.append(event)
        if on_step:
            on_step(event)

    def finish_abort(s, reason):
        s.status, s.reason = "aborted", reason
        out.aborted[s.name] = reason
        s.gen.close()

    def step(s):
        if s.status == "new":
            s.tx = engine.begin(s.name)
            s.status, s.begin_index = "active", len(begun)
            begun.append(s)
        if s.op is None:
            try:
                s.op = s.gen.send(s.result) if s.started else next(s.gen)
                s.started = True
            except StopIteration:
                s.op = ("commit",)
        op = s.op
        try:
            if op[0] == "commit":
                engine.commit(s.tx)
                result = None
            elif op[0] == "abort":
                engine.abort(s.tx, "user abort")
                emit(s, "aborted", "user abort")
                finish_abort(s, "user abort")
                return True
            else:
                result = engine.execute(s.tx, op)
        except Blocked as b:
            if s.blocked_on != b.holders:
                s.blocked_on = b.holders
                emit(s, "blocked", sorted(b.holders, key=str))
            return False
        except Aborted as a:
            emit(s, "aborted", a.reason)
            finish_abort(s, a.reason)
            return True
        s.blocked_on = set()
        if op[0] == "commit":
            s.status = "committed"
            out.committed.append(s.name)
            emit(s, "commit")
        else:
            if op[0] in READ_OPS:
                s.reads.append(result)
            emit(s, "ok", result)
        s.op, s.result = None, result
        s.tokens -= 1
        return True

    def runnable(s):
        return s.status in ("new", "active") and s.tokens > 0

    def drain(first=None):
        while True:
            progress = False
            order = ([first] if first is not None else []) + [s for s in begun if s is not first]
            for s in order:
                if runnable(s) and step(s):
                    progress = True
            if progress:
                continue
            waits = {s.name: s.blocked_on for s in begun
                     if s.status == "active" and s.blocked_on}
            cycle = find_cycle(waits)
            if not cycle:
                return
            # The youngest transaction in the cycle has done the least work: abort it.
            victim = max((sessions[n] for n in cycle), key=lambda s: s.begin_index)
            engine.abort(victim.tx, "deadlock")
            emit(victim, "aborted", "deadlock victim")
            finish_abort(victim, "deadlock")

    for name in schedule:
        s = sessions[name]
        if s.status in ("committed", "aborted"):
            continue
        s.tokens += 1
        drain(first=s)
    for s in begun:
        if s.status == "active":
            s.tokens = 10 ** 9
    drain()
    stuck = [s.name for s in begun if s.status == "active"]
    if stuck:
        raise RuntimeError(f"transactions stuck without a deadlock cycle: {stuck}")
    out.reads = {s.name: s.reads for s in begun}
    out.final = engine.committed_state()
    return out


def serial_apply(state, op):
    """The meaning of every operation when transactions run one at a time."""
    kind = op[0]
    if kind in ("read", "read_for_update"):
        return state.get(op[1])
    if kind == "write":
        state[op[1]] = op[2]
        return None
    if kind == "increment":
        state[op[1]] = (state.get(op[1]) or 0) + op[2]
        return state[op[1]]
    if kind == "scan":
        lo, hi = op[1], op[2]
        return tuple(sorted((k, v) for k, v in state.items() if lo <= k < hi and v is not None))
    raise ValueError(f"unknown op {op}")


def run_serial(programs, order, initial):
    """Run the programs one after another. Returns (reads per txn, final state, all_committed)."""
    state = dict(initial)
    reads = {}
    for name in order:
        gen = programs[name]()
        got = []
        try:
            op = next(gen)
            while True:
                if op[0] == "abort":
                    return reads, state, False
                result = serial_apply(state, op)
                if op[0] in READ_OPS:
                    got.append(result)
                op = gen.send(result)
        except StopIteration:
            pass
        reads[name] = got
    return reads, state, True


def find_serial_order(programs, initial, outcome):
    """Brute force: the first order of the committed transactions whose serial execution
    reproduces every read and the final state, or None (the history was not serializable)."""
    names = list(outcome.committed)
    final = {k: v for k, v in outcome.final.items() if v is not None}
    for order in itertools.permutations(names):
        reads, state, ok = run_serial(programs, order, initial)
        if not ok:
            continue
        state = {k: v for k, v in state.items() if v is not None}
        if state == final and all(reads[n] == outcome.reads[n] for n in names):
            return list(order)
    return None


# ---- random transactions for property-based tests ----------------------------------------
KEYS = ["a", "b", "c", "d"]
INITIAL = {"a": 1, "b": 2, "c": 3, "d": 4}


def random_program(rng, tid):
    """A transaction as data: 2-4 operations; written values depend on what was read."""
    ops = []
    for i in range(rng.randint(2, 4)):
        r = rng.random()
        if r < 0.40:
            ops.append(("read", rng.choice(KEYS)))
        elif r < 0.70:
            ops.append(("write", rng.choice(KEYS + ["b2"]), 100 * tid + i))
        elif r < 0.85:
            ops.append(("scan", "a", "c"))
        else:
            ops.append(("increment", rng.choice(KEYS), tid))

    def program():
        seen = 0
        for op in ops:
            if op[0] == "write":
                yield ("write", op[1], op[2] + seen)
                continue
            result = yield op
            if isinstance(result, tuple):
                seen += sum(v for _, v in result)
            elif result is not None:
                seen += result
    return program


def random_history(rng, n_txn):
    """n_txn random programs and a random interleaving of all their statements."""
    programs = {f"T{i}": random_program(rng, i) for i in range(1, n_txn + 1)}
    tokens = []
    for name, prog in programs.items():
        tokens += [name] * count_statements(prog)
    rng.shuffle(tokens)
    return programs, tokens


def count_statements(prog):
    """A random program's statements + 1 for the commit (its op list has no branches)."""
    state = dict(INITIAL)
    gen = prog()
    count = 1
    try:
        op = next(gen)
        while True:
            count += 1
            op = gen.send(serial_apply(state, op))
    except StopIteration:
        pass
    return count


def _demo():
    def t1():
        x = yield ("read", "x")
        yield ("write", "x", x + 1)

    def t2():
        x = yield ("read", "x")
        yield ("write", "x", x * 10)

    programs = {"T1": t1, "T2": t2}
    for order in (["T1", "T2"], ["T2", "T1"]):
        reads, state, _ = run_serial(programs, order, {"x": 1})
        print(f"serial {' then '.join(order)}: reads {reads}, final {state}")
    fake = Outcome()
    fake.committed, fake.reads, fake.final = ["T1", "T2"], {"T1": [1], "T2": [1]}, {"x": 10}
    found = find_serial_order(programs, {"x": 1}, fake)
    print("history where both read x=1 and the final x=10 (T1's +1 lost):",
          f"serializable as {found}" if found else "NOT serializable")
    print("wait-for graph {A: {B}, B: {C}, C: {A}} has the cycle",
          find_cycle({"A": {"B"}, "B": {"C"}, "C": {"A"}}))


if __name__ == "__main__":
    _demo()
