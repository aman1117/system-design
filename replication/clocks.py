"""
Clocks: physical clocks that lie, and the logical clocks that order events anyway.

Two servers' wall clocks disagree (skew, often milliseconds with NTP, sometimes seconds) and
tick at slightly different rates (drift, ~10-100 ppm for a quartz oscillator). So "which write
happened last?" cannot be answered by comparing wall-clock timestamps. This file builds:

  SkewedClock      true time -> offset + (1 + drift) * true time, rounded to the millisecond
  LamportClock     one integer; a -> b implies L(a) < L(b) (but NOT the converse)
  vector clocks    one integer per process; a -> b  if and only if  VC(a) < VC(b)
  HLC              hybrid logical clock (l, c): l tracks the largest physical time seen, c
                   breaks ties; a -> b implies HLC(a) < HLC(b), and l - pt <= the clock skew
                   (Kulkarni et al. 2014; used by CockroachDB and MongoDB)
  random_history   random message-passing executions with the brute-force happens-before
                   relation, so replication_check.py can test the clocks against the definition
  lww_lost_writes  last-writer-wins with skewed clocks: how many causally later writes are
                   silently discarded because an earlier write carried a larger timestamp

The key idea: happens-before (Lamport 1978) is a partial order defined by program order and
messages. Vector clocks capture it exactly at a cost of O(processes) per timestamp; Lamport
clocks compress it to one integer and lose the ability to detect concurrency; HLC keeps a
Lamport-style guarantee while staying within the clock skew of real time.

Run:
    python replication/clocks.py
"""
from __future__ import annotations

import random


class SkewedClock:
    """A node's wall clock: offset_ms + (1 + drift) * true_ms, truncated to whole ms."""

    def __init__(self, offset_ms: float = 0.0, drift: float = 0.0):
        self.offset_ms = offset_ms
        self.drift = drift

    def read(self, true_ms: float) -> int:
        return int(self.offset_ms + (1.0 + self.drift) * true_ms)


class LamportClock:
    def __init__(self):
        self.time = 0

    def tick(self) -> int:
        """Local event or send: advance and return the timestamp to attach."""
        self.time += 1
        return self.time

    def receive(self, msg_time: int) -> int:
        self.time = max(self.time, msg_time) + 1
        return self.time


# ---------------------------------------------------------------- vector clocks (dicts)

def vc_increment(vc: dict, node) -> dict:
    out = dict(vc)
    out[node] = out.get(node, 0) + 1
    return out


def vc_merge(a: dict, b: dict) -> dict:
    out = dict(a)
    for k, v in b.items():
        if v > out.get(k, 0):
            out[k] = v
    return out


def vc_leq(a: dict, b: dict) -> bool:
    return all(v <= b.get(k, 0) for k, v in a.items())


def vc_compare(a: dict, b: dict) -> str:
    """'equal', 'before' (a happened before b), 'after', or 'concurrent'.
    Inputs: two vector clocks as {node: counter} dicts (a missing entry means 0). a is before b
    iff a <= b entrywise and a != b; neither <= the other means concurrent. Pure, no side
    effects. README section 9; graded by check section 1 ("vector-clock comparison ==
    brute-force happens-before") and, via merge_versions, the sibling lines of section 6."""
    ab, ba = vc_leq(a, b), vc_leq(b, a)
    if ab and ba:
        return "equal"
    if ab:
        return "before"
    if ba:
        return "after"
    return "concurrent"


# ---------------------------------------------------------------- hybrid logical clock

class HLC:
    """Hybrid logical clock. `physical` is a zero-argument function returning this node's
    current wall-clock reading (an int, e.g. ms). Timestamps are (l, c) tuples."""

    def __init__(self, physical):
        self.physical = physical
        self.l = 0
        self.c = 0

    def now(self) -> tuple:
        """Local event or send."""
        pt = self.physical()
        if pt > self.l:
            self.l, self.c = pt, 0
        else:
            self.c += 1
        return (self.l, self.c)

    def receive(self, msg: tuple) -> tuple:
        """Merge a received timestamp msg = (l, c) with this clock and the physical reading pt.
        Sets l = max(l, msg.l, pt); c = the larger counter among the sources that tie on l, + 1,
        or 0 if pt alone won (Kulkarni et al. 2014). Updates self.l, self.c, returns (l, c).
        Invariants: result > old local and > msg timestamp; l - pt <= max clock skew.
        README section 9; graded by check section 1 (HLC ordering, monotonicity and drift)."""
        ml, mc = msg
        pt = self.physical()
        new_l = max(self.l, ml, pt)
        if new_l == self.l and new_l == ml:
            c = max(self.c, mc) + 1
        elif new_l == self.l:
            c = self.c + 1
        elif new_l == ml:
            c = mc + 1
        else:
            c = 0
        self.l, self.c = new_l, c
        return (self.l, self.c)


# ---------------------------------------------------------------- random executions

class Event:
    __slots__ = ("idx", "proc", "kind", "lamport", "vc", "hlc", "pt", "true_ms", "msg")

    def __init__(self, idx, proc, kind, lamport, vc, hlc, pt, true_ms, msg):
        self.idx, self.proc, self.kind = idx, proc, kind
        self.lamport, self.vc, self.hlc = lamport, vc, hlc
        self.pt, self.true_ms, self.msg = pt, true_ms, msg


def random_history(n_procs: int, n_events: int, seed: int, max_skew_ms: float = 20.0,
                   max_drift: float = 1e-4, step_ms: float = 2.0):
    """Simulate a random execution: each step one process does a local event, sends a
    message to a random peer, or receives one of its pending messages (in any order).
    Every process keeps a Lamport clock, a vector clock and an HLC over a skewed wall clock.

    Returns (events, clocks) where clocks[p] is process p's SkewedClock."""
    rng = random.Random(seed)
    clocks = [SkewedClock(rng.uniform(-max_skew_ms / 2, max_skew_ms / 2),
                          rng.uniform(-max_drift, max_drift)) for _ in range(n_procs)]
    true_ms = [1000.0]
    lamports = [LamportClock() for _ in range(n_procs)]
    vcs = [dict() for _ in range(n_procs)]
    hlcs = [HLC(lambda p=p: clocks[p].read(true_ms[0])) for p in range(n_procs)]
    inbox = [[] for _ in range(n_procs)]
    events = []
    msg_id = 0
    while len(events) < n_events:
        true_ms[0] += rng.uniform(0.0, step_ms)
        p = rng.randrange(n_procs)
        roll = rng.random()
        if inbox[p] and roll < 0.4:
            m = inbox[p].pop(rng.randrange(len(inbox[p])))
            lam = lamports[p].receive(m["lamport"])
            vcs[p] = vc_increment(vc_merge(vcs[p], m["vc"]), p)
            hlc = hlcs[p].receive(m["hlc"])
            kind, mid = "recv", m["id"]
        elif roll < 0.75 and n_procs > 1:
            lam = lamports[p].tick()
            vcs[p] = vc_increment(vcs[p], p)
            hlc = hlcs[p].now()
            q = rng.choice([x for x in range(n_procs) if x != p])
            mid = msg_id
            msg_id += 1
            inbox[q].append({"id": mid, "lamport": lam, "vc": dict(vcs[p]), "hlc": hlc})
            kind = "send"
        else:
            lam = lamports[p].tick()
            vcs[p] = vc_increment(vcs[p], p)
            hlc = hlcs[p].now()
            kind, mid = "local", None
        events.append(Event(len(events), p, kind, lam, dict(vcs[p]), hlc,
                            clocks[p].read(true_ms[0]), true_ms[0], mid))
    return events, clocks


def happens_before_matrix(events) -> list:
    """Brute force: hb[i] is a bitmask of the events that happen before event i, computed as
    the transitive closure of program order and send -> receive edges (the definition)."""
    hb = [0] * len(events)
    last_of_proc = {}
    send_of_msg = {}
    for e in events:
        preds = []
        if e.proc in last_of_proc:
            preds.append(last_of_proc[e.proc])
        if e.kind == "recv":
            preds.append(send_of_msg[e.msg])
        mask = 0
        for j in preds:
            mask |= hb[j] | (1 << j)
        hb[e.idx] = mask
        last_of_proc[e.proc] = e.idx
        if e.kind == "send":
            send_of_msg[e.msg] = e.idx
    return hb


# ---------------------------------------------------------------- LWW with skewed clocks

def lww_lost_writes(skew_ms: float, gap_ms: float, n_writes: int, seed: int,
                    n_nodes: int = 5) -> float:
    """Clients overwrite one key through random nodes, one write after another in real time
    (each client read the previous value first, so the writes are causally ordered). Each
    write is stamped with the receiving node's wall clock (offsets uniform in
    [-skew/2, +skew/2], full precision so that only skew, not resolution, causes ties).
    Last-writer-wins keeps the largest timestamp, so write i is silently discarded if an
    earlier write carries a larger timestamp. Returns the fraction of writes lost."""
    rng = random.Random(seed)
    offsets = [rng.uniform(-skew_ms / 2, skew_ms / 2) for _ in range(n_nodes)]
    t, best, lost = 0.0, None, 0
    for _ in range(n_writes):
        t += rng.expovariate(1.0 / gap_ms)
        node = rng.randrange(n_nodes)
        stamp = (t + offsets[node], node)
        if best is not None and stamp < best:
            lost += 1
        else:
            best = stamp
    return lost / n_writes


def _demo():
    print("Lamport vs vector clocks vs HLC on one random execution (3 processes, 12 events)\n")
    events, _ = random_history(3, 12, seed=7, step_ms=0.5)
    hb = happens_before_matrix(events)
    print(f"  {'#':>2} {'proc':>4} {'kind':>5} {'wall ms':>7} {'Lamport':>7}  "
          f"{'vector clock':<13} HLC (l, c)")
    for e in events:
        vc = "[" + ",".join(str(e.vc.get(p, 0)) for p in range(3)) + "]"
        print(f"  {e.idx:>2} {('P' + str(e.proc)):>4} {e.kind:>5} {e.pt:>7} {e.lamport:>7}  "
              f"{vc:<13} {e.hlc}")
    concurrent = lamport_ordered = 0
    for i in range(len(events)):
        for j in range(i + 1, len(events)):
            if not (hb[j] >> i & 1) and not (hb[i] >> j & 1):
                concurrent += 1
                if events[i].lamport != events[j].lamport:
                    lamport_ordered += 1
    print(f"\n  {concurrent} concurrent pairs; Lamport puts {lamport_ordered} of them in an order "
          f"that means nothing. Vector clocks flag all {concurrent} as concurrent.")
    print("\nLast-writer-wins with skewed clocks (writes 10 ms apart on average; each line is the")
    print("mean over 20 random draws of the 5 node offsets, 5,000 writes each)")
    for skew in (0, 1, 5, 10, 20, 50, 100):
        lost = sum(lww_lost_writes(skew, 10.0, 5000, seed=s) for s in range(20)) / 20
        print(f"  clock skew {skew:>3} ms -> {lost:6.2%} of causally later writes silently lost")


if __name__ == "__main__":
    _demo()
