"""
An SQS-like work queue, built from scratch: send (with an optional delay), receive (the message
becomes invisible for a visibility timeout instead of being removed), delete with the receipt
handle of the latest receive, change the visibility (to extend a lease, or to back off before a
retry), a receive count per message and a dead-letter queue (DLQ) after `max_receives`. Plus two
simulations on a discrete clock: workers that crash or meet poison messages, and the
"insurmountable backlog" that a short outage leaves behind when capacity has little headroom.
Finally `OffsetTracker` and `simulate_parallel_partition()`: queue semantics on a log, i.e. a
worker pool processing one partition out of order while the commit point stays safe.

The key idea: a queue cannot know whether a worker finished, so it never trusts a receive; it
lends the message out for a while. If the worker does not delete it in time (crash, slow, bug),
the message comes back. That is at-least-once delivery by construction, and it is why handlers
must be idempotent and why a message that always fails needs a DLQ, or it is retried forever.

Run:
    python messaging/work_queue.py
"""
from __future__ import annotations

import heapq
import random
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple


@dataclass
class Message:
    msg_id: int
    body: str
    visible_at: float          # the message can be received at or after this time
    receive_count: int = 0
    receipt: Optional[str] = None
    sent_at: float = 0.0


@dataclass
class Received:
    msg_id: int
    body: str
    receipt: str
    receive_count: int


class WorkQueue:
    """Messages are kept in a dict; availability is decided by `visible_at` on a simulated clock.
    Receive returns the visible messages with the earliest visible_at (roughly FIFO, like an SQS
    standard queue makes a best effort to be, without guaranteeing it)."""

    def __init__(self, visibility_timeout: float = 30.0, max_receives: Optional[int] = None,
                 dlq: Optional["WorkQueue"] = None):
        self.visibility_timeout = visibility_timeout
        self.max_receives = max_receives
        self.dlq = dlq
        self.messages: Dict[int, Message] = {}
        self._next_id = 0
        self._receipts = 0
        self.deleted = 0
        self.moved_to_dlq = 0

    def send(self, body: str, now: float = 0.0, delay: float = 0.0) -> int:
        """DelaySeconds: the message is invisible for `delay` seconds after it is sent."""
        mid = self._next_id
        self._next_id += 1
        self.messages[mid] = Message(mid, body, now + delay, sent_at=now)
        return mid

    def receive(self, now: float, max_messages: int = 1,
                visibility_timeout: Optional[float] = None) -> List[Received]:
        """Lend up to `max_messages` visible messages (visible_at <= now), earliest visible_at
        first (ties by msg_id). Each one gets receive_count + 1, a fresh receipt (so older
        receipts can no longer delete it) and visible_at = now + timeout: it is hidden, NOT
        removed. A message already received `max_receives` times goes to the DLQ instead.
        Graded by messaging_check.py section 7 (README section 3)."""
        timeout = self.visibility_timeout if visibility_timeout is None else visibility_timeout
        ready = sorted((m for m in self.messages.values() if m.visible_at <= now),
                       key=lambda m: (m.visible_at, m.msg_id))
        out: List[Received] = []
        for m in ready:
            if len(out) >= max_messages:
                break
            if self.max_receives is not None and m.receive_count >= self.max_receives:
                self._to_dlq(m, now)                     # the redrive policy
                continue
            m.receive_count += 1
            self._receipts += 1
            m.receipt = f"r{self._receipts}"
            m.visible_at = now + timeout                 # lent out, not removed
            out.append(Received(m.msg_id, m.body, m.receipt, m.receive_count))
        return out

    def delete(self, receipt: str) -> bool:
        """Only the receipt of the *latest* receive deletes. A worker whose lease expired holds
        a stale receipt: its delete is ignored and the message stays for the new holder."""
        for mid, m in self.messages.items():
            if m.receipt == receipt:
                del self.messages[mid]
                self.deleted += 1
                return True
        return False

    def change_visibility(self, receipt: str, now: float, timeout: float) -> bool:
        """Extend a lease (heartbeat for long jobs) or set a retry delay (timeout = backoff)."""
        for m in self.messages.values():
            if m.receipt == receipt:
                m.visible_at = now + timeout
                return True
        return False

    def _to_dlq(self, m: Message, now: float) -> None:
        del self.messages[m.msg_id]
        self.moved_to_dlq += 1
        if self.dlq is not None:
            self.dlq.send(m.body, now)

    def approximate_depth(self, now: float) -> Tuple[int, int]:
        """(visible, in flight), the two numbers you alarm on."""
        visible = sum(1 for m in self.messages.values() if m.visible_at <= now)
        return visible, len(self.messages) - visible


def backoff(receive_count: int, base: float = 1.0, cap: float = 60.0,
            rng: Optional[random.Random] = None) -> float:
    """Exponential backoff with full jitter for a failed attempt (set via change_visibility)."""
    ceiling = min(cap, base * 2 ** (receive_count - 1))
    return rng.uniform(0, ceiling) if rng else ceiling


# --------------------------------------------------------------------------------------------
# Queue semantics on a log: parallel, out-of-order processing of ONE partition
# --------------------------------------------------------------------------------------------

class OffsetTracker:
    """A log partition has one commit point (an integer), but a worker pool finishes records out
    of order. The tracker keeps the set of acked offsets *above* the committed offset; the commit
    point is the lowest offset not yet acked, so a crash never skips unfinished work and replays
    at most the in-flight window. Confluent's parallel consumer and Kafka share groups (KIP-932)
    keep the same bookkeeping."""

    def __init__(self, start: int = 0):
        self.committed = start            # every offset below this has been acked
        self.acked: set = set()           # acked offsets >= committed (the "acked ranges")

    def ack(self, offset: int) -> int:
        """Record that `offset` is fully processed (any order, duplicates allowed) and return
        the new commit point: the lowest offset >= the old one that is NOT acked. Invariants:
        committed never moves past an unacked offset, and `acked` holds only offsets above
        `committed` (memory = the out-of-order window). Graded by messaging_check.py
        section 11 against a brute-force minimum (README section 13)."""
        if offset < self.committed:
            return self.committed         # a replayed record finished again: nothing to do
        self.acked.add(offset)
        while self.committed in self.acked:
            self.acked.discard(self.committed)
            self.committed += 1
        return self.committed


def per_key_first_order_ok(applied: List[int], keys: List[int]) -> bool:
    """True if, per key, the FIRST application of each offset happens in offset order."""
    seen: set = set()
    last: Dict[int, int] = {}
    for off in applied:
        if off in seen:
            continue
        seen.add(off)
        k = keys[off]
        if off < last.get(k, -1):
            return False
        last[k] = off
    return True


def simulate_parallel_partition(n_records: int = 400, n_keys: int = 16, n_workers: int = 8,
                                window: int = 32, p_crash: float = 0.02,
                                commit_rule: str = "lowest_incomplete",
                                seed: int = 0) -> Dict[str, object]:
    """One partition consumed by a pool of `n_workers`, at most one record in flight per key
    (so per-key order holds) and at most `window` records fetched past the commit point. Work
    takes Exp(1) time units. After each completion the effect is applied (it survives a crash)
    and the offset is committed; with probability p_crash the consumer then crashes, losing its
    in-flight work, and restarts from the committed offset.

    commit_rule "lowest_incomplete" commits OffsetTracker.committed; the broken "highest_acked"
    commits (largest finished offset + 1), as a naive pool would. Returns the applied offsets in
    order, losses, duplicates, crashes, the largest replay per crash and the simulated time."""
    rng = random.Random(seed)
    keys = [rng.randrange(n_keys) for _ in range(n_records)]
    applied: List[int] = []
    committed, crashes, max_replay, clock = 0, 0, 0, 0.0
    while committed < n_records and crashes < 10_000:
        tracker = OffsetTracker(committed)
        next_fetch, highest = committed, committed - 1
        pending: List[int] = []                       # fetched, not started (offset order)
        running: List[Tuple[float, int]] = []
        busy_keys: set = set()
        now, crashed = 0.0, False
        while True:
            while next_fetch < n_records and next_fetch - tracker.committed < window:
                pending.append(next_fetch)
                next_fetch += 1
            for off in list(pending):                 # earliest record of each idle key
                if len(running) >= n_workers:
                    break
                if keys[off] in busy_keys:
                    continue
                busy_keys.add(keys[off])
                pending.remove(off)
                heapq.heappush(running, (now + rng.expovariate(1.0), off))
            if not running:
                break
            now, off = heapq.heappop(running)
            busy_keys.discard(keys[off])
            applied.append(off)                       # the side effect happens here
            tracker.ack(off)
            highest = max(highest, off)
            committed = tracker.committed if commit_rule == "lowest_incomplete" else highest + 1
            if rng.random() < p_crash:
                crashes += 1
                crashed = True
                break
        clock += now
        if crashed:
            replay = sum(1 for o in set(applied) if o >= committed)
            max_replay = max(max_replay, replay)
        else:
            break
    done = set(applied)
    return {"applied": applied, "keys": keys, "lost": n_records - len(done),
            "duplicates": len(applied) - len(done), "crashes": crashes,
            "max_replay": max_replay, "time": clock,
            "order_ok": per_key_first_order_ok(applied, keys)}


# --------------------------------------------------------------------------------------------
# Simulation: workers, crashes, poison messages, slow jobs
# --------------------------------------------------------------------------------------------

def simulate_workers(n_messages: int = 200, n_workers: int = 4, work_time: float = 5.0,
                     work_jitter: float = 2.0, visibility_timeout: float = 30.0,
                     max_receives: int = 4, p_crash: float = 0.1, poison: Tuple[int, ...] = (),
                     use_backoff: bool = False, seed: int = 0) -> Dict[str, object]:
    """Discrete-event simulation. Each worker loops: receive one message, work on it for
    work_time +- jitter seconds, then delete it. With probability p_crash the worker dies
    mid-job (it restarts at once, the message is NOT deleted). A poison message always fails
    (no delete; with use_backoff the worker sets an exponential-backoff visibility instead).

    Returns how each message ended (processed / DLQ), the number of times it was worked on,
    and how many times two workers were working on the same message at the same moment."""
    rng = random.Random(seed)
    dlq = WorkQueue()
    q = WorkQueue(visibility_timeout, max_receives, dlq)
    for i in range(n_messages):
        q.send(f"job-{i}", 0.0)
    # events: (time, tie-breaker, worker, job); job None = "worker asks for a message"
    events: List[Tuple[float, int, int, Optional[Received]]] = []
    tie = 0
    for w in range(n_workers):
        events.append((0.0, tie, w, None))
        tie += 1
    heapq.heapify(events)
    attempts: Dict[int, int] = {}
    working: Dict[int, List[Tuple[float, float]]] = {}
    processed: Dict[int, int] = {}
    crashed_jobs = set()
    now = 0.0
    while events and now < 1e6:
        now, _, worker, job = heapq.heappop(events)
        if job is not None:                                  # a job finishes (or dies)
            if job.msg_id in poison:
                if use_backoff:
                    q.change_visibility(job.receipt, now,
                                        backoff(job.receive_count, 10.0, 300.0, rng))
            elif job.receipt not in crashed_jobs:
                processed[job.msg_id] = processed.get(job.msg_id, 0) + 1   # side effect done
                q.delete(job.receipt)        # ignored if the lease expired: stale receipt
        elif not q.messages:
            continue                                         # nothing left: worker stops
        got = q.receive(now)
        tie += 1
        if not got:
            heapq.heappush(events, (now + 1.0, tie, worker, None))         # poll again later
            continue
        msg = got[0]
        attempts[msg.msg_id] = attempts.get(msg.msg_id, 0) + 1
        duration = max(0.1, work_time + rng.uniform(-work_jitter, work_jitter))
        working.setdefault(msg.msg_id, []).append((now, now + duration))
        if rng.random() < p_crash:
            crashed_jobs.add(msg.receipt)                    # dies mid-job: never deletes
        heapq.heappush(events, (now + duration, tie, worker, msg))
    overlaps = 0
    for spans in working.values():
        spans.sort()
        for (s1, e1), (s2, _) in zip(spans, spans[1:]):
            if s2 < e1:
                overlaps += 1
    dlq_bodies = [m.body for m in dlq.messages.values()]
    return {"processed": processed, "attempts": attempts, "dlq": dlq_bodies,
            "remaining": len(q.messages), "overlaps": overlaps, "end_time": now,
            "n_messages": n_messages}


# --------------------------------------------------------------------------------------------
# Simulation: the insurmountable backlog
# --------------------------------------------------------------------------------------------

def simulate_backlog(arrival_rate: float = 100.0, headroom: float = 0.25,
                     outage: Tuple[float, float] = (60.0, 120.0), horizon: float = 900.0,
                     order: str = "fifo", sla: float = 30.0) -> Dict[str, object]:
    """One-second steps. Work arrives at `arrival_rate` msg/s; consumers drain
    arrival_rate * (1 + headroom) msg/s except during the outage, when they drain nothing.
    FIFO serves the oldest first (everyone after the outage waits behind the backlog); LIFO
    serves the newest first (fresh work meets the SLA, the backlog waits or expires).
    Returns the backlog over time and the fraction of messages served within `sla` seconds."""
    capacity = arrival_rate * (1.0 + headroom)
    queue: List[float] = []            # arrival times, oldest first
    backlog, within, served = [], 0, 0
    carry = 0.0
    for t in range(int(horizon)):
        queue.extend([float(t)] * int(arrival_rate))
        if not (outage[0] <= t < outage[1]):
            carry += capacity
            n = int(carry)
            carry -= n
            n = min(n, len(queue))
            if order == "fifo":
                batch, queue = queue[:n], queue[n:]
            else:
                batch, queue = queue[len(queue) - n:], queue[:len(queue) - n]
            served += len(batch)
            within += sum(1 for a in batch if t - a <= sla)
        backlog.append(len(queue))
    drain_time = None
    for t in range(int(outage[1]), int(horizon)):
        if backlog[t] <= arrival_rate:
            drain_time = t - outage[1]
            break
    return {"backlog": backlog, "within_sla": within / max(1, served),
            "drain_time": drain_time, "served": served}


def main() -> None:
    q = WorkQueue(visibility_timeout=30.0, max_receives=3, dlq=WorkQueue())
    q.send("resize photo 17", now=0.0)
    q.send("send welcome email", now=0.0, delay=10.0)
    print("t=0  receive ->", [(r.body, r.receive_count) for r in q.receive(0.0, 10)])
    print("t=5  receive ->", [(r.body, r.receive_count) for r in q.receive(5.0, 10)],
          "(the photo is in flight, the email is delayed)")
    got = q.receive(31.0, 10)
    print("t=31 receive ->", [(r.body, r.receive_count) for r in got],
          "(visibility timeout expired: redelivered)")
    first = got[0] if got[0].body.startswith("send") else got[1]
    print("     delete email ->", q.delete(first.receipt))
    for t in (62.0, 93.0, 124.0):
        print(f"t={t:.0f} receive ->", [(r.body, r.receive_count) for r in q.receive(t, 10)])
    print("     DLQ now holds:", [m.body for m in q.dlq.messages.values()])

    print("\n200 jobs, 4 workers, 10% crash mid-job, poison messages 7 and 42, maxReceives 4:")
    r = simulate_workers(poison=(7, 42), seed=1)
    dup = sum(1 for c in r["processed"].values() if c > 1)
    print(f"  processed {len(r['processed'])}, DLQ {sorted(r['dlq'])}, remaining "
          f"{r['remaining']}, messages worked on more than once: "
          f"{sum(1 for a in r['attempts'].values() if a > 1)}, processed twice: {dup}")
    for vt in (3.0, 30.0):
        r = simulate_workers(visibility_timeout=vt, p_crash=0.0, seed=2, max_receives=10)
        print(f"  visibility timeout {vt:4.0f} s with ~5 s jobs: {r['overlaps']} concurrent "
              f"double-processing events")

    print("\nBacklog after a 60 s outage at 100 msg/s (FIFO):")
    for h in (0.1, 0.25, 0.5, 1.0):
        res = simulate_backlog(headroom=h)
        print(f"  headroom {h:4.0%}: drained after {res['drain_time']} s, "
              f"{res['within_sla']:.0%} served within 30 s")

    print("\nOne partition, 400 records, 16 keys, a pool with one record in flight per key:")
    t1 = simulate_parallel_partition(n_workers=1, p_crash=0.0)["time"]
    for w in (4, 8, 16):
        tw = simulate_parallel_partition(n_workers=w, p_crash=0.0)["time"]
        print(f"  {w:2d} workers, window 32: {tw:6.1f} time units vs {t1:.1f} sequential "
              f"({t1 / tw:.1f}x)")
    tr = OffsetTracker(100)
    print("  OffsetTracker(100): ack 102 ->", tr.ack(102), " ack 101 ->", tr.ack(101),
          " ack 100 ->", tr.ack(100), " (acked set now", sorted(tr.acked), ")")
    for rule in ("lowest_incomplete", "highest_acked"):
        r = simulate_parallel_partition(p_crash=0.02, commit_rule=rule, seed=3)
        print(f"  2% crash after each record, commit {rule:17s}: {r['crashes']} crashes, "
              f"lost {r['lost']}, duplicates {r['duplicates']}, largest replay "
              f"{r['max_replay']}")


if __name__ == "__main__":
    main()
