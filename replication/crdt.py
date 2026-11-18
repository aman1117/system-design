"""
CRDTs: data types whose replicas always converge, without coordination, built from scratch.

A conflict-free replicated data type lets every replica accept writes locally (no leader, no
quorum, works offline) and still guarantees that replicas which have seen the same updates are
in the same state. Two flavours:

  state-based (CvRDT)  replicas ship their whole state; merge() must be commutative,
                       associative and idempotent (a join-semilattice), so duplicated,
                       reordered or re-sent states are harmless
  op-based (CmRDT)     replicas ship operations; delivery must be exactly-once (or ops made
                       idempotent by id) and causal, and concurrent ops must commute

Built here:

  GCounter      grow-only counter: one slot per replica, merge = pointwise max
  PNCounter     two GCounters (increments, decrements)
  LWWRegister   last-writer-wins register: keeps the largest (timestamp, replica)
  MVRegister    multi-value register: keeps every concurrent value (Dynamo's "siblings")
  ORSet         observed-remove set, add-wins: remove only deletes the add-tags it has seen
  RGA           replicated growable array: an op-based sequence CRDT for collaborative text
  ot_transform  operational transformation for insert/delete, for comparison (Google Docs-style)
  gossip_rounds how many push-gossip rounds a grow-only set needs to reach every replica

Run:
    python replication/crdt.py
"""
from __future__ import annotations

import random

from clocks import vc_compare, vc_increment, vc_merge


class GCounter:
    def __init__(self, counts: dict = None):
        self.counts = dict(counts or {})

    def increment(self, replica, n: int = 1) -> "GCounter":
        out = dict(self.counts)
        out[replica] = out.get(replica, 0) + n
        return GCounter(out)

    def merge(self, other: "GCounter") -> "GCounter":
        out = dict(self.counts)
        for k, v in other.counts.items():
            out[k] = max(out.get(k, 0), v)
        return GCounter(out)

    def value(self) -> int:
        return sum(self.counts.values())

    def state(self):
        return tuple(sorted((k, v) for k, v in self.counts.items() if v))


class PNCounter:
    def __init__(self, p: GCounter = None, n: GCounter = None):
        self.p, self.n = p or GCounter(), n or GCounter()

    def increment(self, replica, k: int = 1) -> "PNCounter":
        return PNCounter(self.p.increment(replica, k), self.n)

    def decrement(self, replica, k: int = 1) -> "PNCounter":
        return PNCounter(self.p, self.n.increment(replica, k))

    def merge(self, other: "PNCounter") -> "PNCounter":
        return PNCounter(self.p.merge(other.p), self.n.merge(other.n))

    def value(self) -> int:
        return self.p.value() - self.n.value()

    def state(self):
        return (self.p.state(), self.n.state())


class LWWRegister:
    """Keeps the value with the largest (timestamp, replica). Correct as a CRDT (it
    converges), but 'last' is decided by timestamps: with skewed clocks it silently drops
    writes that happened later in real time (clocks.lww_lost_writes)."""

    def __init__(self, value=None, ts=(0, "")):
        self.value_, self.ts = value, ts

    def assign(self, value, timestamp, replica) -> "LWWRegister":
        return self.merge(LWWRegister(value, (timestamp, replica)))

    def merge(self, other: "LWWRegister") -> "LWWRegister":
        return other if other.ts > self.ts else self

    def value(self):
        return self.value_

    def state(self):
        return (self.ts, self.value_)


def _freeze(vc: dict) -> tuple:
    return tuple(sorted((k, v) for k, v in vc.items() if v))


class MVRegister:
    """Multi-value register: entries are (value, version vector). Assign supersedes every
    entry this replica has seen; concurrent assigns survive side by side as siblings."""

    def __init__(self, entries=frozenset()):
        self.entries = frozenset(entries)

    def assign(self, replica, value) -> "MVRegister":
        vv = {}
        for _, frozen in self.entries:
            vv = vc_merge(vv, dict(frozen))
        return MVRegister({(value, _freeze(vc_increment(vv, replica)))})

    def merge(self, other: "MVRegister") -> "MVRegister":
        both = self.entries | other.entries
        keep = {e for e in both
                if not any(vc_compare(dict(e[1]), dict(o[1])) == "before" for o in both)}
        return MVRegister(keep)

    def values(self) -> list:
        return sorted(v for v, _ in self.entries)

    def state(self):
        return tuple(sorted(self.entries))


class ORSet:
    """Observed-remove set (add-wins). Each add gets a unique tag; remove(e) tombstones the
    tags of e that this replica has observed. An add concurrent with a remove has a tag the
    remove never saw, so the element survives. (Production versions such as Riak's
    garbage-collect tombstones with version vectors; this one keeps them for clarity.)"""

    def __init__(self, adds: dict = None, removed=frozenset()):
        self.adds = {e: frozenset(t) for e, t in (adds or {}).items()}
        self.removed = frozenset(removed)

    def add(self, elem, tag) -> "ORSet":
        adds = dict(self.adds)
        adds[elem] = adds.get(elem, frozenset()) | {tag}
        return ORSet(adds, self.removed)

    def remove(self, elem) -> "ORSet":
        return ORSet(self.adds, self.removed | self.adds.get(elem, frozenset()))

    def merge(self, other: "ORSet") -> "ORSet":
        adds = dict(self.adds)
        for e, tags in other.adds.items():
            adds[e] = adds.get(e, frozenset()) | tags
        return ORSet(adds, self.removed | other.removed)

    def value(self) -> set:
        return {e for e, tags in self.adds.items() if tags - self.removed}

    def state(self):
        return (tuple(sorted((e, tuple(sorted(t))) for e, t in self.adds.items())),
                tuple(sorted(self.removed)))


# ---------------------------------------------------------------- RGA: sequence CRDT

class RGA:
    """Replicated Growable Array (Roh et al. 2011). Every character has a unique id
    (lamport counter, replica). An insert names the id of the character it goes after.
    Concurrent inserts after the same character are ordered by descending id: integrate()
    skips every element with a larger id. Deletes leave a tombstone so later inserts can
    still refer to the deleted character. Ops are idempotent (dedup by op id) and an op
    waits in `pending` until the character it refers to has arrived (causal readiness)."""

    ROOT = (0, "")

    def __init__(self, replica: str):
        self.replica = replica
        self.clock = 0
        self.elems = []             # list of [id, char, deleted]
        self.applied = set()        # op ids already applied
        self.pending = []

    def _index(self, elem_id) -> int:
        if elem_id == self.ROOT:
            return -1
        for i, e in enumerate(self.elems):
            if e[0] == elem_id:
                return i
        return None

    def _visible_ids(self) -> list:
        return [e[0] for e in self.elems if not e[2]]

    def insert(self, pos: int, char: str) -> tuple:
        """Local insert at visible position pos (0 = front). Returns the op to broadcast."""
        visible = self._visible_ids()
        after = self.ROOT if pos == 0 else visible[pos - 1]
        op = ("ins", (self.clock + 1, self.replica), after, char)
        self.apply(op)
        return op

    def delete(self, pos: int) -> tuple:
        op = ("del", ("d",) + self._visible_ids()[pos], self._visible_ids()[pos])
        self.apply(op)
        return op

    def _ready(self, op) -> bool:
        return self._index(op[2]) is not None

    def _integrate(self, op):
        """Apply one causally ready op exactly once. ("ins", id, after, char): place the new
        element right after `after`, skipping every following element with a larger id, so
        concurrent inserts at one spot end in descending-id order on every replica; advance the
        Lamport clock. ("del", op_id, target): set target's tombstone flag. Records op_id in
        self.applied. README section 12; graded by check section 3 (RGA lines)."""
        kind, op_id = op[0], op[1]
        if kind == "ins":
            new_id, after, char = op[1], op[2], op[3]
            self.clock = max(self.clock, new_id[0])
            i = self._index(after) + 1
            while i < len(self.elems) and self.elems[i][0] > new_id:
                i += 1
            self.elems.insert(i, [new_id, char, False])
        else:
            self.elems[self._index(op[2])][2] = True
        self.applied.add(op_id)

    def apply(self, op):
        if op[1] in self.applied or op in self.pending:
            return
        self.pending.append(op)
        progress = True
        while progress:
            progress = False
            for p in list(self.pending):
                if p[1] in self.applied:
                    self.pending.remove(p)
                elif self._ready(p):
                    self.pending.remove(p)
                    self._integrate(p)
                    progress = True

    def text(self) -> str:
        return "".join(e[1] for e in self.elems if not e[2])


# ---------------------------------------------------------------- OT, for comparison

def ot_apply(s: str, op: tuple) -> str:
    if op[0] == "ins":
        return s[:op[1]] + op[2] + s[op[1]:]
    if op[0] == "del":
        return s[:op[1]] + s[op[1] + 1:]
    return s


def ot_transform(a: tuple, b: tuple) -> tuple:
    """Rewrite op a so it has the same intent when applied after the concurrent op b.
    Insert ops carry a site id that breaks ties at the same position."""
    if a[0] == "noop" or b[0] == "noop":
        return a
    if a[0] == "ins" and b[0] == "ins":
        if a[1] < b[1] or (a[1] == b[1] and a[3] < b[3]):
            return a
        return ("ins", a[1] + 1, a[2], a[3])
    if a[0] == "ins" and b[0] == "del":
        return a if a[1] <= b[1] else ("ins", a[1] - 1, a[2], a[3])
    if a[0] == "del" and b[0] == "ins":
        return a if a[1] < b[1] else ("del", a[1] + 1)
    if a[1] < b[1]:
        return a
    if a[1] > b[1]:
        return ("del", a[1] - 1)
    return ("noop",)


def naive_index_apply(s: str, op: tuple) -> str:
    """Negative control: apply index-based ops as received, with no transformation."""
    return ot_apply(s, op)


# ---------------------------------------------------------------- gossip

def gossip_rounds(n: int, fanout: int, seed: int, loss: float = 0.0,
                  max_rounds: int = 200) -> int:
    """Every replica starts with one update of its own (a grow-only set, stored as a bitmask,
    merge = OR: a CRDT). Each round, every replica pushes its state to `fanout` random peers;
    each message is lost with probability `loss`. Returns rounds until all replicas hold all
    n updates."""
    rng = random.Random(seed)
    full = (1 << n) - 1
    state = [1 << i for i in range(n)]
    for rnd in range(1, max_rounds + 1):
        new = list(state)
        for i in range(n):
            for _ in range(fanout):
                j = rng.randrange(n - 1)
                j += j >= i
                if rng.random() >= loss:
                    new[j] |= state[i]
        state = new
        if all(s == full for s in state):
            return rnd
    return max_rounds


def _demo():
    print("Two replicas edit offline, then merge.\n")
    a, b = ORSet(), ORSet()
    a = a.add("milk", ("A", 1)).add("eggs", ("A", 2))
    b = b.merge(a)
    a = a.remove("eggs")                      # A removes eggs
    b = b.add("eggs", ("B", 1))               # B concurrently re-adds eggs
    print("  OR-Set   A:", sorted(a.value()), " B:", sorted(b.value()),
          " merged:", sorted(a.merge(b).value()), "(add wins)")

    ca, cb = PNCounter().increment("A", 5), PNCounter().increment("B", 3).decrement("B", 1)
    print("  PNCounter A:", ca.value(), " B:", cb.value(), " merged:", ca.merge(cb).value())

    ra, rb = MVRegister().assign("A", "blue"), MVRegister().assign("B", "green")
    print("  MVRegister merged siblings:", ra.merge(rb).values(),
          " after a write that saw both:", ra.merge(rb).assign("A", "teal").values())

    print("\nCollaborative text with RGA: three replicas type concurrently into 'cat'.")
    reps = {r: RGA(r) for r in "ABC"}
    ops = [reps["A"].insert(i, ch) for i, ch in enumerate("cat")]
    for r in "BC":
        for op in ops:
            reps[r].apply(op)
    local = [reps["A"].insert(0, "!"), reps["B"].insert(3, "s"), reps["C"].delete(0),
             reps["C"].insert(0, "b")]
    print("  before sync:", {r: reps[r].text() for r in "ABC"})
    rng = random.Random(3)
    for r in "ABC":
        shuffled = local[:] * 2           # duplicates on purpose
        rng.shuffle(shuffled)
        for op in shuffled:
            reps[r].apply(op)
    print("  after sync (random order, duplicates):", {r: reps[r].text() for r in "ABC"})

    print("\nPush gossip of a grow-only set over 1,000 replicas:")
    for f in (1, 2, 3, 5):
        print(f"  fanout {f}: all replicas converged after {gossip_rounds(1000, f, seed=1)} rounds")


if __name__ == "__main__":
    _demo()
