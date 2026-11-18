"""
Consumer groups, built from scratch: a group coordinator that tracks members by heartbeat,
bumps a generation id on every membership change and hands out partitions with one of three
assignors (range, round-robin, sticky); offset commits fenced by generation; and two
simulations: at-least-once consumption with random consumer crashes (count the duplicates and
check nothing is lost and per-key order holds), and consumer lag vs the number of consumers.

The key idea: a partition is consumed by exactly one member of a group at a time, so the
partition is the unit of parallelism AND of ordering. A crash moves the partition to another
member, which resumes from the last *committed* offset: everything processed after that commit
is processed again. That is at-least-once, and the commit interval sets how many duplicates.

Run:
    python messaging/consumer_group.py
"""
from __future__ import annotations

import itertools
import random
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

from log_broker import PartitionLog, partition_for

TP = Tuple[str, int]                     # (topic, partition)
Assignment = Dict[str, List[TP]]


# --------------------------------------------------------------------------------------------
# Assignors: who reads which partition
# --------------------------------------------------------------------------------------------

def range_assign(members: List[str], partitions: List[TP],
                 previous: Optional[Assignment] = None) -> Assignment:
    """Kafka's RangeAssignor: per topic, sorted members get contiguous ranges; the first
    (n % m) members get one extra partition. Balanced per topic, can be lopsided across many
    topics (member 0 gets the extra partition of *every* topic)."""
    members = sorted(members)
    out: Assignment = {m: [] for m in members}
    for topic in sorted(set(t for t, _ in partitions)):
        parts = sorted(p for p in partitions if p[0] == topic)
        per, extra = divmod(len(parts), len(members))
        start = 0
        for i, m in enumerate(members):
            n = per + (1 if i < extra else 0)
            out[m].extend(parts[start:start + n])
            start += n
    return out


def round_robin_assign(members: List[str], partitions: List[TP],
                       previous: Optional[Assignment] = None) -> Assignment:
    """RoundRobinAssignor: all partitions of all topics, dealt like cards to sorted members."""
    members = sorted(members)
    out: Assignment = {m: [] for m in members}
    for i, tp in enumerate(sorted(partitions)):
        out[members[i % len(members)]].append(tp)
    return out


def sticky_assign(members: List[str], partitions: List[TP],
                  previous: Optional[Assignment] = None) -> Assignment:
    """Sticky assignor: perfectly balanced (everyone gets floor or ceil of P/m) AND moves as few
    partitions as possible. Each surviving member keeps up to its quota of what it had; the
    ceil quotas go to the members that already own the most; orphans fill the gaps."""
    previous = previous or {}
    members = sorted(members)
    valid = set(partitions)
    owned: Dict[str, List[TP]] = {}
    claimed = set()
    for m in members:
        mine = [tp for tp in sorted(previous.get(m, [])) if tp in valid and tp not in claimed]
        claimed.update(mine)
        owned[m] = mine
    base, extra = divmod(len(partitions), len(members))
    by_owned = sorted(members, key=lambda m: (-len(owned[m]), m))
    quota = {m: base + (1 if i < extra else 0) for i, m in enumerate(by_owned)}
    out = {m: owned[m][:quota[m]] for m in members}
    taken = set(tp for tps in out.values() for tp in tps)
    free = [tp for tp in sorted(partitions) if tp not in taken]
    for m in members:
        while len(out[m]) < quota[m]:
            out[m].append(free.pop(0))
    return out


ASSIGNORS = {"range": range_assign, "roundrobin": round_robin_assign, "sticky": sticky_assign}


def owner_map(assignment: Assignment) -> Dict[TP, str]:
    return {tp: m for m, tps in assignment.items() for tp in tps}


def moved(before: Assignment, after: Assignment) -> int:
    """Partitions whose owner changed (each one is a pause + a cache/state reload)."""
    a, b = owner_map(before), owner_map(after)
    return sum(1 for tp, m in b.items() if a.get(tp) != m)


def min_moves_bruteforce(members: List[str], partitions: List[TP],
                         previous: Assignment) -> int:
    """Reference for the sticky assignor: try every way to hand out the ceil quotas and keep as
    much of each member's previous ownership as its quota allows."""
    members = sorted(members)
    prev_owner = owner_map(previous)
    owned = {m: sum(1 for tp in partitions if prev_owner.get(tp) == m) for m in members}
    base, extra = divmod(len(partitions), len(members))
    best = 0
    for lucky in itertools.combinations(members, extra):
        kept = sum(min(owned[m], base + (1 if m in lucky else 0)) for m in members)
        best = max(best, kept)
    return len(partitions) - best


# --------------------------------------------------------------------------------------------
# The group coordinator
# --------------------------------------------------------------------------------------------

class GroupCoordinator:
    """Membership by heartbeat, a generation id per rebalance, assignments, committed offsets.
    A commit from an old generation is rejected (ILLEGAL_GENERATION): a consumer that was
    kicked out (e.g. a long GC pause) cannot overwrite the new owner's progress."""

    def __init__(self, partitions: List[TP], assignor: str = "range",
                 session_timeout: float = 10.0):
        self.partitions = list(partitions)
        self.assign_fn = ASSIGNORS[assignor]
        self.session_timeout = session_timeout
        self.last_heartbeat: Dict[str, float] = {}
        self.generation = 0
        self.assignment: Assignment = {}
        self.committed: Dict[TP, int] = {}
        self.rebalances = 0
        self.total_moved = 0

    def join(self, member: str, now: float = 0.0) -> None:
        self.last_heartbeat[member] = now
        self._rebalance()

    def leave(self, member: str) -> None:
        if self.last_heartbeat.pop(member, None) is not None:
            self._rebalance()

    def heartbeat(self, member: str, now: float) -> bool:
        if member not in self.last_heartbeat:
            return False                 # REBALANCE_IN_PROGRESS / UNKNOWN_MEMBER: rejoin
        self.last_heartbeat[member] = now
        return True

    def expire(self, now: float) -> List[str]:
        dead = [m for m, t in self.last_heartbeat.items() if now - t > self.session_timeout]
        for m in dead:
            del self.last_heartbeat[m]
        if dead:
            self._rebalance()
        return dead

    def _rebalance(self) -> None:
        self.generation += 1
        self.rebalances += 1
        members = sorted(self.last_heartbeat)
        new = self.assign_fn(members, self.partitions, self.assignment) if members else {}
        self.total_moved += moved(self.assignment, new)
        self.assignment = new

    def commit(self, member: str, generation: int, tp: TP, offset: int) -> bool:
        if generation != self.generation or member not in self.last_heartbeat:
            return False
        self.committed[tp] = offset
        return True


# --------------------------------------------------------------------------------------------
# Simulation 1: at-least-once consumption with crashes
# --------------------------------------------------------------------------------------------

@dataclass
class Consumer:
    name: str
    generation: int = -1
    position: Dict[TP, int] = field(default_factory=dict)
    uncommitted: Dict[TP, int] = field(default_factory=dict)


def produce_keyed(n_messages: int, n_partitions: int, n_keys: int, keyed: bool,
                  rng: random.Random) -> List[PartitionLog]:
    """Messages 'key:seq' where seq counts per key. keyed=True uses partition_for(key);
    keyed=False sprays them over random partitions (no per-key order possible)."""
    logs = [PartitionLog(segment_bytes=1 << 16) for _ in range(n_partitions)]
    seq: Dict[str, int] = {}
    for _ in range(n_messages):
        key = f"k{rng.randrange(n_keys)}"
        s = seq.get(key, 0)
        seq[key] = s + 1
        p = partition_for(key, n_partitions) if keyed else rng.randrange(n_partitions)
        logs[p].append(key, f"{key}:{s}")
    return logs


def simulate_consumption(n_messages: int = 2000, n_partitions: int = 6, n_consumers: int = 3,
                         commit_every: int = 10, p_crash: float = 0.002,
                         mode: str = "at_least_once", keyed: bool = True, n_keys: int = 40,
                         batch: int = 5, restart_after: int = 3, assignor: str = "sticky",
                         seed: int = 0) -> Dict[str, object]:
    """Round-based simulation. Each round every live consumer (in random order) polls a batch
    from each of its partitions and processes it. at_least_once: process, then commit every
    `commit_every` records. at_most_once: commit the batch's end offset, then process. A crash
    (probability `p_crash` after each record) kills the consumer before it commits; the group
    rebalances (live members commit what they have first, as a well-behaved
    onPartitionsRevoked does) and the new owner resumes from the committed offset. The crashed
    consumer rejoins `restart_after` rounds later."""
    rng = random.Random(seed)
    logs = produce_keyed(n_messages, n_partitions, n_keys, keyed, rng)
    tps = [("orders", p) for p in range(n_partitions)]
    coord = GroupCoordinator(tps, assignor=assignor)
    consumers = {f"c{i}": Consumer(f"c{i}") for i in range(n_consumers)}
    for name in consumers:
        coord.join(name)
    processed: List[Tuple[int, int, str]] = []        # (partition, offset, value)
    down: Dict[str, int] = {}
    crashes = 0

    def commit_all() -> None:
        for c in consumers.values():
            if c.name in down or c.generation != coord.generation:
                continue
            for tp, pos in c.position.items():
                if tp in coord.assignment.get(c.name, []):
                    coord.commit(c.name, c.generation, tp, pos)
                    c.uncommitted[tp] = 0

    def sync(c: Consumer) -> None:
        if c.generation != coord.generation:          # new assignment: resume from commits
            c.generation = coord.generation
            c.position = {tp: coord.committed.get(tp, 0) for tp in coord.assignment[c.name]}
            c.uncommitted = {tp: 0 for tp in c.position}

    for rnd in range(100000):
        for name, back in sorted(down.items()):
            if rnd >= back:
                del down[name]
                commit_all()
                coord.join(name)
        live = [c for n, c in sorted(consumers.items()) if n not in down]
        rng.shuffle(live)
        for c in live:
            if c.name in down:
                continue
            sync(c)
            for tp in list(c.position):
                log = logs[tp[1]]
                records = log.read(c.position[tp], batch)
                if mode == "at_most_once" and records:
                    coord.commit(c.name, c.generation, tp, records[-1].offset + 1)
                for rec in records:
                    processed.append((tp[1], rec.offset, rec.value))
                    c.position[tp] = rec.offset + 1
                    c.uncommitted[tp] += 1
                    if rng.random() < p_crash:
                        crashes += 1
                        down[c.name] = rnd + restart_after
                        break
                    if mode == "at_least_once" and c.uncommitted[tp] >= commit_every:
                        coord.commit(c.name, c.generation, tp, c.position[tp])
                        c.uncommitted[tp] = 0
                if c.name in down:
                    commit_all()
                    coord.leave(c.name)
                    break
                if not records and c.uncommitted[tp]:
                    coord.commit(c.name, c.generation, tp, c.position[tp])   # idle: flush
                    c.uncommitted[tp] = 0
        done = all(coord.committed.get(tp, 0) == logs[tp[1]].log_end_offset for tp in tps)
        if done and not down:
            break

    total = sum(log.log_end_offset for log in logs)
    unique = set((p, o) for p, o, _ in processed)
    return {"logs": logs, "processed": processed, "total": total, "crashes": crashes,
            "lost": total - len(unique), "duplicates": len(processed) - len(unique),
            "rebalances": coord.rebalances}


def per_key_order_ok(processed: List[Tuple[int, int, str]]) -> Tuple[bool, int]:
    """Per key, the FIRST time each message is processed must be in sequence order (replays
    after a crash may repeat a suffix, but never jump ahead). Returns (ok, violations)."""
    seen = set()
    last: Dict[str, int] = {}
    violations = 0
    for p, o, value in processed:
        if (p, o) in seen:
            continue
        seen.add((p, o))
        key, s = value.split(":")
        if int(s) < last.get(key, -1):
            violations += 1
        last[key] = max(last.get(key, -1), int(s))
    return violations == 0, violations


# --------------------------------------------------------------------------------------------
# Simulation 2: consumer lag vs consumers in the group
# --------------------------------------------------------------------------------------------

def simulate_lag(n_consumers: int, n_partitions: int = 12, rate_per_partition: float = 1000.0,
                 consumer_capacity: float = 2500.0, duration: float = 60.0, dt: float = 0.1,
                 crash_at: Optional[float] = None, session_timeout: float = 10.0
                 ) -> Tuple[List[float], List[float]]:
    """Fluid model: each partition receives `rate_per_partition` msg/s; each consumer can
    process `consumer_capacity` msg/s, shared over its assigned partitions. One partition goes
    to at most one consumer, so consumers beyond the partition count sit idle. Optionally one
    consumer dies at `crash_at`; its partitions stall until the session timeout expires and
    the group rebalances. Returns (times, total lag in messages)."""
    tps = [("t", p) for p in range(n_partitions)]
    coord = GroupCoordinator(tps, assignor="range", session_timeout=session_timeout)
    for i in range(n_consumers):
        coord.join(f"c{i:02d}")
    lag = [0.0] * n_partitions
    times, totals = [], []
    dead: Optional[str] = None
    steps = int(round(duration / dt))
    for k in range(steps + 1):
        now = k * dt
        if crash_at is not None and dead is None and now >= crash_at:
            dead = sorted(coord.last_heartbeat)[0]
        for m in list(coord.last_heartbeat):
            if m != dead:
                coord.heartbeat(m, now)
        coord.expire(now)
        for p in range(n_partitions):
            lag[p] += rate_per_partition * dt
        for m, parts in coord.assignment.items():
            if m == dead or not parts:
                continue
            budget = consumer_capacity * dt
            # share capacity: serve partitions with backlog, equal split, redistribute leftovers
            active = [tp[1] for tp in parts]
            while budget > 1e-9 and active:
                share = budget / len(active)
                nxt = []
                for p in active:
                    take = min(share, lag[p])
                    lag[p] -= take
                    budget -= take
                    if lag[p] > 1e-9:
                        nxt.append(p)
                if len(nxt) == len(active):
                    break
                active = nxt
        times.append(now)
        totals.append(sum(lag))
    return times, totals


def main() -> None:
    tps = [("orders", p) for p in range(6)] + [("payments", p) for p in range(6)]
    members = ["c0", "c1", "c2", "c3", "c4"]
    print("12 partitions (2 topics x 6) over 5 consumers:")
    for name, fn in ASSIGNORS.items():
        a = fn(members, tps)
        print(f"  {name:10s}: partitions per member {[len(a[m]) for m in members]}")

    print("\nMembership changes with 24 partitions, partitions that changed owner:")
    tps = [("t", p) for p in range(24)]
    for name, fn in ASSIGNORS.items():
        prev = fn(["c0", "c1", "c2", "c3"], tps)
        join = fn(["c0", "c1", "c2", "c3", "c4"], tps, prev)
        leave = fn(["c0", "c2", "c3", "c4"], tps, join)
        print(f"  {name:10s}: c4 joins -> {moved(prev, join):2d} moved, c1 leaves -> "
              f"{moved(join, leave):2d} moved (minimum possible: "
              f"{min_moves_bruteforce(['c0', 'c1', 'c2', 'c3', 'c4'], tps, prev)} and "
              f"{min_moves_bruteforce(['c0', 'c2', 'c3', 'c4'], tps, join)})")

    print("\nAt-least-once vs at-most-once, 2,000 messages, 6 partitions, 3 consumers, crashes:")
    for mode in ("at_least_once", "at_most_once"):
        r = simulate_consumption(mode=mode, commit_every=10, seed=3)
        ok, bad = per_key_order_ok(r["processed"])
        print(f"  {mode:13s}: {r['crashes']} crashes, {r['rebalances']} rebalances, "
              f"lost {r['lost']}, duplicates {r['duplicates']}, per-key order ok: {ok}")

    print("\nConsumer lag after 60 s, 12 partitions x 1,000 msg/s, 2,500 msg/s per consumer:")
    for c in (3, 4, 5, 6, 12, 16):
        _, lag = simulate_lag(c)
        print(f"  {c:2d} consumers: lag {lag[-1]:9,.0f} messages")


if __name__ == "__main__":
    main()
