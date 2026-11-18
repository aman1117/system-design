"""
Leaderless replication, Dynamo style: N/R/W quorums, vector-clock siblings, sloppy quorums with
hinted handoff, read repair, Merkle anti-entropy, and PBS staleness, over a simulated network.

There is no leader. A key lives on the first N distinct nodes clockwise from hash(key) on a
ring (its "home" or preference list). A put is sent to all N and succeeds when W of them ack;
a get is sent to all N and returns when R of them reply. If R + W > N every read quorum
overlaps every write quorum, so (absent failures and concurrent writes) a read sees the latest
acknowledged write. Everything here runs on a discrete-event simulator: messages take random
latencies, nodes go down and come back, and nothing sleeps.

  Sim             event queue with simulated time (ms)
  Cluster         nodes on a ring with virtual nodes; put()/get() with per-call R, W, sloppy
  Version         (value, vector clock); concurrent versions are kept side by side (siblings)
                  and the client merges them on its next write (Dynamo's shopping cart)
  sloppy quorum   if a home node is down, the write goes to the next healthy node on the ring
                  with a hint "this belongs to X"; a background task hands it off when X is back
  read repair     after a get, replicas that returned an older version are sent the newest
  anti_entropy()  two replicas compare Merkle trees (merkle.py) and exchange only the
                  differing keys
  pbs_consistency probabilistically bounded staleness (Bailis et al. 2012): the probability
                  that a read t ms after a write commits sees it, by Monte Carlo (WARS model)

Run:
    python replication/leaderless.py
"""
from __future__ import annotations

import hashlib
import heapq
import math
import random

from clocks import vc_compare, vc_merge
from merkle import MerkleTree, diff


def exp_latency(mean_ms: float = 1.0):
    return lambda rng: rng.expovariate(1.0 / mean_ms)


def pareto_latency(scale_ms: float = 0.5, alpha: float = 1.5):
    """Heavy tail: most messages are fast, a few are very slow (GC pauses, queues)."""
    return lambda rng: scale_ms * rng.paretovariate(alpha)


class Sim:
    def __init__(self):
        self.now = 0.0
        self.queue = []
        self.seq = 0

    def schedule(self, delay: float, fn, *args):
        heapq.heappush(self.queue, (self.now + delay, self.seq, fn, args))
        self.seq += 1

    def run_until(self, cond, timeout: float) -> bool:
        deadline = self.now + timeout
        while not cond():
            if not self.queue or self.queue[0][0] > deadline:
                self.now = deadline
                return False
            t, _, fn, args = heapq.heappop(self.queue)
            self.now = t
            fn(*args)
        return True

    def run_for(self, dt: float):
        self.run_until(lambda: False, dt)


class Version:
    __slots__ = ("value", "vc")

    def __init__(self, value, vc: dict):
        self.value, self.vc = value, dict(vc)

    def key(self):
        return (repr(self.value), tuple(sorted(self.vc.items())))

    def __repr__(self):
        clock = ",".join(f"{k}:{v}" for k, v in sorted(self.vc.items()))
        return f"{self.value!r}@{{{clock}}}"


def merge_versions(*groups) -> list:
    """Union of versions, minus every version dominated by (happened before) another.
    Inputs: lists of Version (value + vector clock) from replicas or a client write. Returns
    the sibling set: every version not strictly before another, duplicates (same key) once,
    sorted by Version.key so all replicas agree. Concurrent writes must both survive.
    README section 10; graded by check sections 6-7 (siblings, read repair, version vectors)."""
    allv = [v for g in groups for v in g]
    out = []
    for v in allv:
        if any(vc_compare(v.vc, o.vc) == "before" for o in allv):
            continue
        if any(v.key() == o.key() for o in out):
            continue
        out.append(v)
    return sorted(out, key=Version.key)


def covers(have: list, versions: list) -> bool:
    """True if every version in `versions` is equal to or dominated by one in `have`."""
    return all(any(vc_compare(v.vc, h.vc) in ("before", "equal") for h in have)
               for v in versions)


def context_of(versions: list) -> dict:
    ctx = {}
    for v in versions:
        ctx = vc_merge(ctx, v.vc)
    return ctx


class Node:
    def __init__(self, name: str):
        self.name = name
        self.up = True
        self.data = {}          # key -> list of Version (siblings)
        self.hints = []         # (intended Node, key): data held on someone else's behalf

    def __repr__(self):
        return self.name


class _Op:
    def __init__(self, kind, key, need):
        self.kind, self.key, self.need = kind, key, need
        self.acks = 0
        self.responses = {}
        self.done = False
        self.result = []


class Cluster:
    """A Dynamo-style store. The client talks to a stateless front end ("coordinator") that
    fans requests out to replicas; every message to and from a replica takes latency(rng) ms.
    The coordinator's failure detector is perfect here: it knows which nodes are up."""

    def __init__(self, n_nodes: int = 5, N: int = 3, R: int = 2, W: int = 2, seed: int = 0,
                 latency=None, vnodes: int = 16, sloppy: bool = True, read_repair: bool = True,
                 handoff_every_ms: float = 50.0, trace=None):
        self.N, self.R, self.W = N, R, W
        self.sloppy, self.read_repair = sloppy, read_repair
        self.rng = random.Random(seed)
        self.latency = latency or exp_latency(1.0)
        self.sim = Sim()
        self.nodes = [Node(chr(ord("A") + i) if n_nodes <= 26 else f"n{i}")
                      for i in range(n_nodes)]
        self.ring = sorted((self._hash(f"{n.name}#{v}"), n) for n in self.nodes
                           for v in range(vnodes))
        self.counters = {}
        self.trace = trace
        self.messages = 0
        self.sim.schedule(handoff_every_ms, self._handoff_tick, handoff_every_ms)

    # ------------------------------------------------------------------ placement
    @staticmethod
    def _hash(s: str) -> int:
        return int.from_bytes(hashlib.sha256(s.encode()).digest()[:8], "big")

    def ring_walk(self, key: str) -> list:
        """All distinct nodes, clockwise from hash(key)."""
        h = self._hash(key)
        start = next((i for i, (pos, _) in enumerate(self.ring) if pos >= h), 0)
        seen, order = set(), []
        for i in range(len(self.ring)):
            node = self.ring[(start + i) % len(self.ring)][1]
            if node.name not in seen:
                seen.add(node.name)
                order.append(node)
        return order

    def home(self, key: str) -> list:
        return self.ring_walk(key)[:self.N]

    def targets(self, key: str, sloppy: bool) -> list:
        """(node, hint_for) pairs: the home nodes, with a down home node replaced by the next
        healthy node beyond the home set when the quorum is sloppy."""
        order = self.ring_walk(key)
        spare = [n for n in order[self.N:] if n.up]
        out = []
        for n in order[:self.N]:
            if n.up or not sloppy:
                out.append((n, None))
            elif spare:
                out.append((spare.pop(0), n))
        return out

    # ------------------------------------------------------------------ messaging
    def _log(self, msg: str):
        if self.trace:
            self.trace(self.sim.now, msg)

    def _send(self, dst, label: str, fn, *args):
        """Message to replica dst (None = the coordinator, always up)."""
        self.messages += 1
        delay = self.latency(self.rng)

        def deliver():
            if dst is not None and not dst.up:
                self._log(f"{label} -> {dst.name}: DROPPED (node down)")
                return
            fn(*args)
        self.sim.schedule(delay, deliver)

    # ------------------------------------------------------------------ put
    def put(self, key: str, value, context: dict = None, W: int = None, sloppy: bool = None,
            timeout: float = 100.0):
        """Returns (ok, version). The coordinator increments its own entry in the context."""
        W = self.W if W is None else W
        sloppy = self.sloppy if sloppy is None else sloppy
        actor = next((n.name for n in self.home(key) if n.up), self.home(key)[0].name)
        vc = dict(context or {})
        self.counters[actor] = max(self.counters.get(actor, 0), vc.get(actor, 0)) + 1
        vc[actor] = self.counters[actor]
        version = Version(value, vc)
        op = _Op("put", key, W)
        for node, hint in self.targets(key, sloppy):
            note = f" (hint: for {hint.name})" if hint else ""
            self._log(f"coordinator -> {node.name}: store {key}={version}{note}")
            self._send(node, f"store {key}", self._on_store, node, key, [version], hint, op)
        ok = self.sim.run_until(lambda: op.acks >= W, timeout)
        self._log(f"put {key}={value!r}: {'OK' if ok else 'FAILED'} with {op.acks} ack(s), W={W}")
        return ok, version

    def _on_store(self, node, key, versions, hint, op):
        node.data[key] = merge_versions(node.data.get(key, []), versions)
        if hint is not None and (hint, key) not in node.hints:
            node.hints.append((hint, key))
        if op is not None:
            self._send(None, "ack", self._on_ack, op, node)

    def _on_ack(self, op, node):
        op.acks += 1
        self._log(f"{node.name} -> coordinator: ack {op.key} ({op.acks} so far, W={op.need})")

    # ------------------------------------------------------------------ get
    def get(self, key: str, R: int = None, sloppy: bool = None, timeout: float = 100.0):
        """Returns (ok, versions). More than one version = concurrent siblings."""
        R = self.R if R is None else R
        sloppy = self.sloppy if sloppy is None else sloppy
        op = _Op("get", key, R)
        nodes = [n for n, _ in self.targets(key, sloppy)]
        for node in nodes:
            self._log(f"coordinator -> {node.name}: read {key}")
            self._send(node, f"read {key}", self._on_read, node, op)
        ok = self.sim.run_until(lambda: op.done, timeout)
        self._log(f"get {key}: {'OK' if ok else 'FAILED'} -> {op.result}")
        return ok, list(op.result)

    def _on_read(self, node, op):
        versions = list(node.data.get(op.key, []))
        self._send(None, "reply", self._on_read_reply, op, node, versions)

    def _on_read_reply(self, op, node, versions):
        op.responses[node.name] = (node, versions)
        self._log(f"{node.name} -> coordinator: {op.key} = {versions or 'not found'}")
        if not op.done:
            if len(op.responses) < op.need:
                return
            op.done = True
        op.result = merge_versions(op.result, *[v for _, v in op.responses.values()])
        if not self.read_repair:
            return
        for name, (n, have) in op.responses.items():
            if op.result and not covers(have, op.result):
                self._log(f"coordinator -> {name}: READ REPAIR {op.key}={op.result}")
                op.responses[name] = (n, list(op.result))
                self._send(n, f"repair {op.key}", self._on_store, n, op.key, list(op.result),
                           None, None)

    # ------------------------------------------------------------------ hinted handoff
    def _handoff_tick(self, every):
        for node in self.nodes:
            if not node.up:
                continue
            for intended, key in list(node.hints):
                if intended.up:
                    self._log(f"{node.name} -> {intended.name}: HINTED HANDOFF {key}="
                              f"{node.data.get(key)}")
                    self._send(intended, f"handoff {key}", self._on_handoff, intended, node, key,
                               list(node.data.get(key, [])))
        self.sim.schedule(every, self._handoff_tick, every)

    def _on_handoff(self, intended, holder, key, versions):
        intended.data[key] = merge_versions(intended.data.get(key, []), versions)
        self._send(holder, "handoff ack", self._on_handoff_ack, holder, intended, key)

    def _on_handoff_ack(self, holder, intended, key):
        if (intended, key) in holder.hints:
            holder.hints.remove((intended, key))
            if holder not in self.home(key) and not any(k == key for _, k in holder.hints):
                holder.data.pop(key, None)
            self._log(f"{intended.name} -> {holder.name}: handoff ack {key}; "
                      f"{holder.name} drops its hinted copy")

    # ------------------------------------------------------------------ anti-entropy
    def anti_entropy(self, a: Node, b: Node, depth: int = 8):
        """Compare Merkle trees over the keys both nodes are home replicas for; exchange only
        the differing keys. Returns (keys repaired, merkle stats)."""
        def items(node):
            out = {}
            for k, vs in node.data.items():
                if a in self.home(k) and b in self.home(k):
                    out[k] = repr(sorted(v.key() for v in vs))
            return out
        keys, stats = diff(MerkleTree(items(a), depth), MerkleTree(items(b), depth))
        for k in keys:
            merged = merge_versions(a.data.get(k, []), b.data.get(k, []))
            a.data[k] = list(merged)
            b.data[k] = list(merged)
        return keys, stats

    def node(self, name: str) -> Node:
        return next(n for n in self.nodes if n.name == name)


# ---------------------------------------------------------------- PBS: how stale, how often

def pbs_consistency(N: int, R: int, W: int, t_ms: float, trials: int, seed: int,
                    latency=None, propagate: bool = True) -> float:
    """Probability that a read issued t_ms after a write committed returns it (WARS model of
    Bailis et al.): the write reaches replica i after W_i, its ack returns after A_i; the
    write commits at the W-th smallest W_i + A_i. The read reaches replica j after R_j and
    its reply returns after S_j; the coordinator uses the first R replies. The read is
    consistent if any of those R replicas had the write when it served the read.
    propagate=False: replicas outside the first W never get the write (no anti-entropy)."""
    rng = random.Random(seed)
    lat = latency or exp_latency(1.0)
    good = 0
    for _ in range(trials):
        w = [lat(rng) for _ in range(N)]
        a = [lat(rng) for _ in range(N)]
        by_ack = sorted(range(N), key=lambda i: w[i] + a[i])
        commit = w[by_ack[W - 1]] + a[by_ack[W - 1]]
        has = set(by_ack[:W]) if not propagate else set(range(N))
        start = commit + t_ms
        r = [lat(rng) for _ in range(N)]
        s = [lat(rng) for _ in range(N)]
        first = sorted(range(N), key=lambda j: r[j] + s[j])[:R]
        good += any(j in has and start + r[j] >= w[j] for j in first)
    return good / trials


def pbs_no_propagation_closed_form(N: int, R: int, W: int) -> float:
    """If only the W acked replicas ever hold the write, a uniformly random read quorum misses
    all of them with probability C(N-W, R) / C(N, R)."""
    return 1.0 - math.comb(N - W, R) / math.comb(N, R)


def cluster_consistency(N: int, R: int, W: int, t_ms: float, trials: int, seed: int,
                        latency=None) -> float:
    """The same probability measured on the real Cluster: put, wait t_ms, get, check."""
    c = Cluster(n_nodes=N, N=N, R=R, W=W, seed=seed, latency=latency, read_repair=False)
    good = 0
    for i in range(trials):
        key = f"k{i}"
        c.put(key, i)
        c.sim.run_for(t_ms)
        _, got = c.get(key)
        good += any(v.value == i for v in got)
        c.sim.run_for(50.0)
    return good / trials


def write_availability(n_nodes: int, N: int, W: int, p_down: float, trials: int, seed: int,
                       sloppy: bool) -> float:
    """Fraction of writes that can reach W replicas when each node is independently down with
    probability p_down. Strict: W of the N home nodes must be up. Sloppy: any W healthy
    nodes clockwise (Dynamo's 'always writeable')."""
    c = Cluster(n_nodes=n_nodes, N=N, seed=seed)
    rng = random.Random(seed)
    ok = 0
    for i in range(trials):
        for n in c.nodes:
            n.up = rng.random() >= p_down
        targets = c.targets(f"key{i}", sloppy)
        ok += sum(1 for n, _ in targets if n.up) >= W
    for n in c.nodes:
        n.up = True
    return ok / trials


def strict_availability_closed_form(N: int, W: int, p_down: float) -> float:
    q = 1.0 - p_down
    return sum(math.comb(N, k) * q ** k * p_down ** (N - k) for k in range(W, N + 1))


def _demo():
    print("A 5-node Dynamo-style cluster, N=3, R=2, W=2\n")
    c = Cluster(seed=1)
    print("  home nodes of 'cart:alice':", c.home("cart:alice"))
    ok, v1 = c.put("cart:alice", ["book"])
    print(f"  put ['book'] -> {ok}, version {v1}")
    _, got = c.get("cart:alice")
    print(f"  get -> {got}")
    print("\nTwo clients update the cart concurrently from the same context:")
    ctx = context_of(got)
    a_name, b_name = c.home("cart:alice")[0], c.home("cart:alice")[1]
    a_name.up = False                     # first write coordinated with A down -> actor B
    c.put("cart:alice", ["book", "pen"], ctx)
    a_name.up = True
    b_name.up = False
    c.sim.run_for(20.0)
    c.put("cart:alice", ["book", "mug"], ctx)
    b_name.up = True
    c.sim.run_for(200.0)
    _, got = c.get("cart:alice", R=3)
    print(f"  get -> {len(got)} siblings: {got}")
    merged = sorted(set(x for v in got for x in v.value))
    c.put("cart:alice", merged, context_of(got))
    _, got = c.get("cart:alice", R=3)
    print(f"  client merges (union) and writes back -> {got}")
    print("\nPBS: P(read sees a write committed t ms earlier), N=3, exponential 1 ms latencies")
    for R, W in ((1, 1), (1, 2), (2, 1), (2, 2)):
        row = [pbs_consistency(3, R, W, t, 4000, seed=1) for t in (0.0, 1.0, 5.0)]
        print(f"  R={R} W={W}: t=0 {row[0]:.3f}   t=1 ms {row[1]:.3f}   t=5 ms {row[2]:.3f}")


if __name__ == "__main__":
    _demo()
