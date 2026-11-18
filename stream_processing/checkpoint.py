"""
Exactly-once stream processing from scratch: aligned checkpoint barriers (the Chandy-Lamport
snapshot specialised to a DAG), a replayable log, crash and recovery, and transactional vs
idempotent vs naive sinks.

The key idea (Carbone et al. 2015, "Lightweight Asynchronous Snapshots for Distributed
Dataflows", the algorithm behind Apache Flink): the job coordinator periodically asks every
source to inject a *barrier* n into its output streams, right after recording its read offset
in the log. Barriers flow with the data. An operator with several inputs *aligns*: when barrier
n arrives on one input it stops reading that input until barrier n has arrived on all of them,
then snapshots its state and forwards the barrier. The set {source offsets, operator states}
at barrier n is a consistent cut: every record before the barrier is reflected in the state,
none after. After a crash you restore the last complete snapshot, rewind the sources to its
offsets, and replay: the state ends up exactly as if nothing had happened.

State is "exactly-once"; *output* is exactly-once only if the sink cooperates: either a
transactional sink that publishes a checkpoint's output only when that checkpoint completes
(two-phase commit), or an idempotent sink whose writes can be repeated safely.

The topology simulated here:

    log partitions --> P source tasks --hash(key)--> K counting operators --> 1 sink --> output

A seeded scheduler picks which task runs next, so message interleavings are random but
reproducible. `crash_at` lists scheduler steps at which the whole job dies (in-memory state,
in-flight messages and the sink's open transaction are lost; the log and the committed output
survive).

Run:
    python stream_processing/checkpoint.py
"""
from __future__ import annotations

import random
import zlib
from collections import Counter, deque
from dataclasses import dataclass, field
from typing import Callable, Deque, Dict, List, Optional, Sequence, Set, Tuple

Record = Tuple[str, int]                 # (key, value)


def make_log(n_partitions: int = 3, per_partition: int = 150, n_keys: int = 6,
             seed: int = 0) -> List[List[Record]]:
    """A replayable, partitioned log (think Kafka topic): reading is by (partition, offset)."""
    rng = random.Random(seed)
    keys = [f"k{i}" for i in range(n_keys)]
    return [[(rng.choice(keys), rng.randint(1, 9)) for _ in range(per_partition)]
            for _ in range(n_partitions)]


def route(key: str, n: int) -> int:
    return zlib.crc32(key.encode()) % n


@dataclass
class Msg:
    kind: str                            # "rec" or "barrier"
    key: str = ""
    value: int = 0
    ckpt: int = 0


@dataclass
class Result:
    committed: List[Tuple[str, int, int]]          # what downstream readers saw
    state: Dict[str, Tuple[int, int]]              # final operator state: key -> (count, sum)
    checkpoints: int
    restores: int
    replayed: int                                  # log records read more than once
    steps: int
    max_aligning: int                              # peak records held back by alignment
    log: List[str] = field(default_factory=list)


class Job:
    """One run of the pipeline. Call run() once."""

    def __init__(self, partitions: Sequence[Sequence[Record]], n_ops: int = 2,
                 interval: int = 40, align: bool = True, sink: str = "transactional",
                 seed: int = 0, crash_at: Sequence[int] = (), capacity: int = 8,
                 trace: Optional[Callable[[str], None]] = None):
        assert sink in ("transactional", "idempotent", "direct")
        self.parts, self.n_ops, self.interval = partitions, n_ops, interval
        self.cap = capacity                                # bounded channels = backpressure
        self.align, self.sink_mode = align, sink
        self.rng = random.Random(seed)
        self.crash_at = set(crash_at)
        self.trace = trace or (lambda s: None)
        self.P = len(partitions)
        self.committed: List[Tuple[str, int, int]] = []    # external system: survives crashes
        self.upserts: Dict[Tuple[str, int], int] = {}     # idempotent sink's table
        self.snapshots: Dict[int, Dict] = {}
        self.last_complete = 0
        self.snapshots[0] = {"offsets": [0] * self.P, "ops": [{} for _ in range(n_ops)]}
        self.read_upto = [0] * self.P                      # highest offset ever read
        self.replayed = self.restores = self.max_aligning = 0
        self._restore(0)

    # ------------------------------------------------------------ lifecycle

    def _restore(self, n: int) -> None:
        snap = self.snapshots[n]
        self.offsets = list(snap["offsets"])
        self.ops = [{k: list(v) for k, v in s.items()} for s in snap["ops"]]
        self.chan: Dict[Tuple[int, int], Deque[Msg]] = {
            (p, o): deque() for p in range(self.P) for o in range(self.n_ops)}
        self.out: List[Deque[Msg]] = [deque() for _ in range(self.n_ops)]
        self.op_barriers: List[Set[int]] = [set() for _ in range(self.n_ops)]
        self.sink_barriers: Set[int] = set()
        self.sink_pending: List[Tuple[str, int, int]] = []
        self.staged: Dict[int, List[Tuple[str, int, int]]] = {}
        self.in_progress: Optional[int] = None
        self.inject: Set[int] = set()
        self.acks: Set[str] = set()
        self.emitted_since = 0
        self.next_id = max(self.snapshots) + 1

    def _crash(self, step: int) -> None:
        lost = sum(len(q) for q in self.chan.values()) + sum(len(q) for q in self.out)
        self.trace(f"step {step}: CRASH. lost {lost} in-flight messages, all operator state "
                   f"and the sink's open transaction ({len(self.sink_pending)} rows)")
        self.snapshots = {n: s for n, s in self.snapshots.items() if n <= self.last_complete}
        self._restore(self.last_complete)
        self.restores += 1
        self.trace(f"          restore checkpoint {self.last_complete}: offsets "
                   f"{self.offsets}, rewind the log and replay")

    def _trigger(self) -> None:
        n = self.next_id
        self.next_id += 1
        self.in_progress, self.inject, self.acks = n, set(range(self.P)), set()
        self.snapshots[n] = {"offsets": [None] * self.P, "ops": [None] * self.n_ops}
        self.emitted_since = 0
        self.trace(f"coordinator: trigger checkpoint {n}")

    def _ack(self, who: str) -> None:
        self.acks.add(who)
        if len(self.acks) == self.P + self.n_ops + 1:
            n = self.in_progress
            self.last_complete, self.in_progress = n, None
            if self.sink_mode == "transactional":
                self.committed.extend(self.staged.pop(n, []))
            self.trace(f"coordinator: checkpoint {n} COMPLETE (offsets "
                       f"{self.snapshots[n]['offsets']}); sink commits its transaction")

    # ------------------------------------------------------------ tasks

    def _source(self, p: int) -> None:
        if p in self.inject:
            self.inject.discard(p)
            self.snapshots[self.in_progress]["offsets"][p] = self.offsets[p]
            for o in range(self.n_ops):
                self.chan[(p, o)].append(Msg("barrier", ckpt=self.in_progress))
            self.trace(f"source {p}: offset {self.offsets[p]} saved, barrier "
                       f"{self.in_progress} injected")
            self._ack(f"src{p}")
            return
        key, value = self.parts[p][self.offsets[p]]
        if self.offsets[p] < self.read_upto[p]:
            self.replayed += 1
        self.offsets[p] += 1
        self.read_upto[p] = max(self.read_upto[p], self.offsets[p])
        self.chan[(p, route(key, self.n_ops))].append(Msg("rec", key, value))
        self.emitted_since += 1

    def _operator(self, o: int, p: int) -> None:
        msg = self.chan[(p, o)].popleft()
        if msg.kind == "rec":
            acc = self.ops[o].setdefault(msg.key, [0, 0])
            acc[0] += 1
            acc[1] += msg.value
            self.out[o].append(Msg("rec", msg.key, acc[0], acc[1]))
            return
        self.op_barriers[o].add(p)
        if len(self.op_barriers[o]) < self.P:
            if self.align:
                self.trace(f"op {o}: barrier {msg.ckpt} from source {p}; block that input "
                           f"until the other barriers arrive")
            return
        self.snapshots[msg.ckpt]["ops"][o] = {k: list(v) for k, v in self.ops[o].items()}
        self.op_barriers[o] = set()
        self.out[o].append(Msg("barrier", ckpt=msg.ckpt))
        self.trace(f"op {o}: all barriers {msg.ckpt} in, snapshot state "
                   f"{dict(sorted((k, v[0]) for k, v in self.ops[o].items()))}, forward barrier")
        self._ack(f"op{o}")

    def _sink(self, o: int) -> None:
        msg = self.out[o].popleft()
        if msg.kind == "rec":
            row = (msg.key, msg.value, msg.ckpt)       # (key, running count, running sum)
            if self.sink_mode == "direct":
                self.committed.append(row)
            elif self.sink_mode == "idempotent":
                self.upserts[(row[0], row[1])] = row[2]
            else:
                self.sink_pending.append(row)
            return
        self.sink_barriers.add(o)
        if len(self.sink_barriers) == self.n_ops:
            self.staged[msg.ckpt] = self.sink_pending
            self.sink_pending, self.sink_barriers = [], set()
            self.trace(f"sink: barrier {msg.ckpt} aligned, pre-commit "
                       f"{len(self.staged[msg.ckpt])} rows")
            self._ack("sink")

    def _enabled(self) -> List[Tuple]:
        acts: List[Tuple] = []
        for p in range(self.P):
            if p in self.inject:
                acts.append(("src", p))
            elif self.offsets[p] < len(self.parts[p]):
                key = self.parts[p][self.offsets[p]][0]
                if len(self.chan[(p, route(key, self.n_ops))]) < self.cap:
                    acts.append(("src", p))
        for o in range(self.n_ops):
            if len(self.out[o]) < self.cap:
                for p in range(self.P):
                    if self.chan[(p, o)] and not (self.align and p in self.op_barriers[o]):
                        acts.append(("op", o, p))
            if self.out[o] and o not in self.sink_barriers:
                acts.append(("sink", o))
        return acts

    def _aligning(self) -> int:
        return sum(len(self.chan[(p, o)]) for o in range(self.n_ops)
                   for p in self.op_barriers[o])

    def run(self, max_steps: int = 200000) -> Result:
        step = 0
        while step < max_steps:
            step += 1
            if step in self.crash_at:
                self._crash(step)
            exhausted = all(self.offsets[p] == len(self.parts[p]) for p in range(self.P))
            if self.in_progress is None and (self.emitted_since >= self.interval or exhausted):
                if exhausted and self.last_complete and \
                        self.snapshots[self.last_complete]["offsets"] == \
                        [len(x) for x in self.parts] and not self._enabled():
                    break
                self._trigger()
            acts = self._enabled()
            if not acts:
                continue
            act = self.rng.choice(acts)
            if act[0] == "src":
                self._source(act[1])
            elif act[0] == "op":
                self._operator(act[1], act[2])
            else:
                self._sink(act[1])
            self.max_aligning = max(self.max_aligning, self._aligning())
        state: Dict[str, Tuple[int, int]] = {}
        for s in self.ops:
            state.update({k: (v[0], v[1]) for k, v in s.items()})
        committed = self.committed
        if self.sink_mode == "idempotent":
            committed = [(k, c, s) for (k, c), s in sorted(self.upserts.items())]
        return Result(committed, state, self.last_complete, self.restores, self.replayed,
                      step, self.max_aligning)


def run_job(partitions, **kw) -> Result:
    return Job(partitions, **kw).run()


def expected_output(partitions) -> Tuple[Counter, Dict[str, Tuple[int, int]]]:
    """The batch answer: per key, one output row per record with counts 1..n (sums depend on
    the interleaving, counts do not), and the final (count, sum) per key."""
    rows: Counter = Counter()
    final: Dict[str, List[int]] = {}
    for part in partitions:
        for key, value in part:
            acc = final.setdefault(key, [0, 0])
            acc[0] += 1
            acc[1] += value
    for key, (n, _) in final.items():
        for c in range(1, n + 1):
            rows[(key, c)] += 1
    return rows, {k: (v[0], v[1]) for k, v in final.items()}


def exactly_once(result: Result, partitions) -> bool:
    rows, final = expected_output(partitions)
    got = Counter((k, c) for k, c, _ in result.committed)
    return got == rows and result.state == final


def demo() -> None:
    log = make_log()
    total = sum(len(p) for p in log)
    base = run_job(log, seed=1)
    print(f"no crash: {len(base.committed)} rows committed for {total} records, "
          f"{base.checkpoints} checkpoints, exactly-once: {exactly_once(base, log)}")
    for align, sink in ((True, "transactional"), (True, "idempotent"), (False, "transactional"),
                        (True, "direct")):
        bad, replayed = 0, 0
        for trial in range(30):
            crash = random.Random(trial).randint(200, 1400)
            r = run_job(log, seed=trial, align=align, sink=sink, crash_at=[crash])
            bad += not exactly_once(r, log)
            replayed += r.replayed
        print(f"align={align!s:5} sink={sink:13}: {bad:2}/30 crashed runs NOT exactly-once, "
              f"mean replayed {replayed / 30:.0f} records")
    for interval in (10, 40, 160):
        rs = [run_job(log, seed=t, interval=interval,
                      crash_at=[random.Random(t).randint(200, 1400)]) for t in range(30)]
        print(f"checkpoint every {interval:>3} records: {sum(r.checkpoints for r in rs) / 30:5.1f}"
              f" checkpoints per run, {sum(r.replayed for r in rs) / 30:6.1f} records replayed")


if __name__ == "__main__":
    demo()
