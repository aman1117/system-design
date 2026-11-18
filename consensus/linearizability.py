"""
A linearizability checker for key-value register histories (Wing & Gong 1993, with the
memoization of Lowe 2017 and the per-key decomposition used by Knossos/Porcupine).

A history is a set of operations, each with an invocation time, a response time (or none: the
client gave up, so the operation may or may not have taken effect) and a result. The history is
linearizable if you can pick one instant inside each operation's interval (its linearization
point) so that executing the operations one at a time in that order on a single register gives
exactly the observed results. Operations whose response never came are optional: they may be
placed anywhere after their invocation, or nowhere.

The search: repeatedly pick an operation that may go next (no other pending operation finished
before it started), apply it to the model, recurse; backtrack on a wrong result. Memoizing
(set of linearized ops, register value) turns the exponential search into something fast for
the histories real systems produce. Linearizability is *local* (Herlihy & Wing 1990): a
history is linearizable iff each key's sub-history is, so keys are checked separately.

Run:
    python consensus/linearizability.py     (checks a few hand-made histories and explains)
"""
from __future__ import annotations

import itertools
import random
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Tuple

INF = float("inf")


@dataclass
class Op:
    """One client operation: kind is "put" (a = value), "get", or "cas" (a = old, b = new)."""
    process: str
    kind: str
    key: str
    a: Any
    b: Any
    invoke: float
    response: Optional[float] = None   # None: never answered (indeterminate)
    result: Any = None


def step(state, op: Op) -> Tuple[bool, Any]:
    """Apply op to a register holding `state`; return (result matches, new state)."""
    if op.kind == "put":
        return True, op.a
    if op.kind == "get":
        return op.result == state, state
    if op.kind == "cas":
        if op.response is None:              # unknown result: it counts only if it took effect
            return state == op.a, op.b
        if op.result:
            return state == op.a, op.b
        return state != op.a, state
    raise ValueError(op.kind)


@dataclass
class Verdict:
    ok: bool
    states_explored: int
    explanation: str = ""
    culprits: List[Op] = field(default_factory=list)   # ops that could not be placed


def check_key(ops: List[Op], init=None) -> Verdict:
    """Is this single-key history linearizable? DFS over (linearized set, value) with a memo.
    Input: one key's ops (unanswered gets dropped, unanswered puts/CAS optional) and the initial
    value. Returns Verdict(ok, states_explored, explanation, culprits = ops stuck at the deepest
    point). Wing & Gong search with Lowe's memo; an op may go next only if invoked before every
    pending op's response. README section 3; graded by check section 5 (vs brute force, the
    anomaly lines) and the "client histories through Raft are linearizable" line."""
    ops = sorted((o for o in ops if not (o.kind == "get" and o.response is None)),
                 key=lambda o: o.invoke)   # an unanswered read constrains nothing
    resp = [o.response if o.response is not None else INF for o in ops]
    required = 0
    for i, o in enumerate(ops):
        if o.response is not None:
            required |= 1 << i
    seen = set()
    best = [0, 0]   # (number of answered ops linearized, mask) at the deepest point

    def search(done: int, state) -> bool:
        if done & required == required:
            return True
        if (done, state) in seen:
            return False
        seen.add((done, state))
        depth = bin(done & required).count("1")
        if depth > best[0]:
            best[0], best[1] = depth, done
        horizon = min(resp[i] for i in range(len(ops)) if not done >> i & 1)
        for i, o in enumerate(ops):
            if o.invoke > horizon:
                break                  # someone else finished before this op started
            if done >> i & 1:
                continue
            ok, nxt = step(state, o)
            if ok and search(done | 1 << i, nxt):
                return True
        return False

    if search(0, init):
        return Verdict(True, len(seen))
    stuck = _stuck(ops, resp, best[1])
    text = "no valid next operation among: " + "; ".join(describe(o) for o in stuck[:4])
    return Verdict(False, len(seen), text, stuck)


def _stuck(ops, resp, done) -> List[Op]:
    """At the deepest point of the search: the answered ops that were eligible to go next."""
    left = [i for i in range(len(ops)) if not done >> i & 1]
    horizon = min(resp[i] for i in left)
    return [ops[i] for i in left if ops[i].invoke <= horizon and ops[i].response is not None]


def describe(o: Op) -> str:
    args = {"put": f"{o.a}", "get": "", "cas": f"{o.a}->{o.b}"}[o.kind]
    end = f"{o.response:.0f}" if o.response is not None else "?"
    res = "" if o.kind == "put" else f" = {o.result}"
    sep = ", " if args else ""
    return f"{o.process} {o.kind}({o.key}{sep}{args}){res} [{o.invoke:.0f}, {end}]"


def check_history(ops: List[Op], init=None) -> Verdict:
    """Linearizability is local: check every key's sub-history on its own."""
    by_key: Dict[str, List[Op]] = {}
    for o in ops:
        by_key.setdefault(o.key, []).append(o)
    explored = 0
    for key in sorted(by_key):
        v = check_key(by_key[key], init)
        explored += v.states_explored
        if not v.ok:
            return Verdict(False, explored, f"key {key}: {v.explanation}", v.culprits)
    return Verdict(True, explored)


# --------------------------------------------------------------------------- reference


def brute_force(ops: List[Op], init=None) -> bool:
    """The definition, literally: try every subset of the unanswered ops and every ordering
    that respects real time. Exponential; only for tiny histories (the check's oracle)."""
    by_key: Dict[str, List[Op]] = {}
    for o in ops:
        by_key.setdefault(o.key, []).append(o)
    return all(_brute_key(v, init) for v in by_key.values())


def _brute_key(ops: List[Op], init) -> bool:
    answered = [o for o in ops if o.response is not None]
    optional = [o for o in ops if o.response is None]
    for k in range(len(optional) + 1):
        for extra in itertools.combinations(optional, k):
            chosen = answered + list(extra)
            for perm in itertools.permutations(chosen):
                if _respects_real_time(perm) and _legal(perm, init):
                    return True
    return False


def _respects_real_time(perm) -> bool:
    for i, a in enumerate(perm):
        for b in perm[i + 1:]:
            if b.response is not None and b.response < a.invoke:
                return False   # b finished before a started, so b must come first
    return True


def _legal(perm, init) -> bool:
    state = init
    for o in perm:
        ok, state = step(state, o)
        if not ok:
            return False
    return True


# --------------------------------------------------------------------------- generators


def random_history(rng: random.Random, n_ops=6, n_procs=3, linearizable_bias=0.5,
                   unanswered=0.15) -> List[Op]:
    """Random single-key history. With probability `linearizable_bias` the results come from
    executing the ops at hidden random points inside their intervals (so it is linearizable);
    otherwise results are random (usually, not always, non-linearizable)."""
    ops, t_free = [], [0.0] * n_procs
    for _ in range(n_ops):
        p = rng.randrange(n_procs)
        start = t_free[p] + rng.uniform(0, 3)
        end = start + rng.uniform(0.5, 6)
        t_free[p] = end
        kind = rng.choice(["put", "put", "get", "get", "cas"])
        a = rng.randint(1, 3) if kind != "get" else None
        b = rng.randint(1, 3) if kind == "cas" else None
        ops.append(Op(f"p{p}", kind, "x", a, b, start, end))
    if rng.random() < linearizable_bias:
        points = sorted(((rng.uniform(o.invoke, o.response), o) for o in ops),
                        key=lambda x: x[0])
        state = None
        for _, o in points:
            if o.kind == "put":
                state = o.a
            elif o.kind == "get":
                o.result = state
            else:
                o.result = state == o.a
                if o.result:
                    state = o.b
    else:
        for o in ops:
            o.result = rng.choice([None, 1, 2, 3]) if o.kind == "get" else \
                (rng.random() < 0.5 if o.kind == "cas" else "ok")
    for o in ops:
        if rng.random() < unanswered:
            o.response, o.result = None, None   # the client never heard back
    return ops


def known_bad_histories() -> Dict[str, List[Op]]:
    """Classic anomalies. Each one is NOT linearizable; a correct checker must say so."""
    return {
        "stale read after a completed write": [
            Op("A", "put", "x", 1, None, 0, 1, "ok"),
            Op("A", "put", "x", 2, None, 2, 3, "ok"),
            Op("B", "get", "x", None, None, 4, 5, 1)],
        "reads go back in time": [
            Op("A", "put", "x", 1, None, 0, 1, "ok"),
            Op("B", "put", "x", 2, None, 2, 10, "ok"),
            Op("C", "get", "x", None, None, 3, 4, 2),
            Op("C", "get", "x", None, None, 5, 6, 1)],
        "two CAS from the same value both succeed": [
            Op("A", "put", "x", 0, None, 0, 1, "ok"),
            Op("B", "cas", "x", 0, 1, 2, 5, True),
            Op("C", "cas", "x", 0, 2, 2, 5, True)],
        "read of a value nobody wrote": [
            Op("A", "put", "x", 1, None, 0, 1, "ok"),
            Op("B", "get", "x", None, None, 2, 3, 7)],
        "lost write: read the initial value after a write completed": [
            Op("A", "put", "x", 1, None, 0, 1, "ok"),
            Op("B", "get", "x", None, None, 2, 3, None)],
    }


def known_good_histories() -> Dict[str, List[Op]]:
    return {
        "read concurrent with a write may see either value": [
            Op("A", "put", "x", 1, None, 0, 1, "ok"),
            Op("A", "put", "x", 2, None, 2, 6, "ok"),
            Op("B", "get", "x", None, None, 3, 4, 1),
            Op("C", "get", "x", None, None, 5, 7, 2)],
        "an unanswered write may take effect late": [
            Op("A", "put", "x", 1, None, 0, 1, "ok"),
            Op("B", "put", "x", 2, None, 2, None, None),
            Op("C", "get", "x", None, None, 3, 4, 1),
            Op("C", "get", "x", None, None, 50, 51, 2)],
    }


def main():
    print("Known non-linearizable histories (the checker must reject them):")
    for name, ops in known_bad_histories().items():
        v = check_history(ops)
        print(f"  {'rejected' if not v.ok else 'ACCEPTED?!'}  {name}\n      {v.explanation}")
    print("\nKnown linearizable histories (the checker must accept them):")
    for name, ops in known_good_histories().items():
        v = check_history(ops)
        print(f"  {'accepted' if v.ok else 'REJECTED?!'}  {name}  ({v.states_explored} states)")
    rng = random.Random(1)
    agree = sum(check_history(h).ok == brute_force(h)
                for h in (random_history(rng) for _ in range(500)))
    print(f"\nChecker vs brute force on 500 random 6-op histories: {agree}/500 agree")


if __name__ == "__main__":
    main()
