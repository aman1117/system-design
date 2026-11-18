"""
Kafka-style transactions, built from scratch: a transactional producer (transactional.id ->
producer id + epoch), a transaction coordinator that writes COMMIT/ABORT markers to every
partition the transaction touched, consumer offsets committed *inside* the transaction, the
last stable offset (LSO) and read_committed consumers, and zombie fencing by epoch.

Then the read-process-write loop (consume from `input`, write to `output`, commit the input
offset) under random crashes: with transactions the committed output is exactly the transformed
input, once each, in order; without them a crash between "write output" and "commit offset"
duplicates output. And a zombie (an instance that paused, was replaced, then woke up) is fenced.

The key idea: "exactly-once" in Kafka is not magic delivery; it is making the output records
and the input offset commit ONE atomic write, so a retry after a crash replays a transaction
that either fully happened or fully didn't. It only covers what lives in Kafka: an external
side effect (an email, a payment API call) inside the loop is still at-least-once.

Run:
    python messaging/transactions.py
"""
from __future__ import annotations

import random
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple


class ProducerFenced(Exception):
    pass


class Crash(Exception):
    pass


@dataclass
class TxRecord:
    offset: int
    value: Optional[str]
    pid: int = -1                 # -1 = non-transactional
    txn: int = -1                 # which transaction of this pid
    control: Optional[str] = None  # 'COMMIT' / 'ABORT' marker


class TxnLog:
    """A partition that understands transaction markers."""

    def __init__(self, name: str):
        self.name = name
        self.records: List[TxRecord] = []
        self.open: Dict[Tuple[int, int], int] = {}          # (pid, txn) -> first offset
        self.status: Dict[Tuple[int, int], str] = {}

    def append(self, value: str, pid: int = -1, txn: int = -1) -> int:
        off = len(self.records)
        if pid >= 0 and (pid, txn) not in self.open and (pid, txn) not in self.status:
            self.open[(pid, txn)] = off
        self.records.append(TxRecord(off, value, pid, txn))
        return off

    def write_marker(self, pid: int, txn: int, control: str) -> None:
        self.records.append(TxRecord(len(self.records), None, pid, txn, control))
        self.open.pop((pid, txn), None)
        self.status[(pid, txn)] = "committed" if control == "COMMIT" else "aborted"

    def last_stable_offset(self) -> int:
        """LSO: the first offset of the oldest open transaction (or the end of the log).
        read_committed consumers never read past it, so one stuck transaction stalls them:
        transaction.timeout.ms exists to bound that."""
        return min(self.open.values(), default=len(self.records))

    def read(self, offset: int, isolation: str = "read_committed") -> List[TxRecord]:
        if isolation == "read_uncommitted":
            return [r for r in self.records[offset:] if r.control is None]
        out = []
        for r in self.records[offset:self.last_stable_offset()]:
            if r.control is None and (r.pid < 0 or self.status.get((r.pid, r.txn)) == "committed"):
                out.append(r)
        return out

    def values(self, isolation: str = "read_committed") -> List[str]:
        return [r.value for r in self.read(0, isolation)]


class TxnCoordinator:
    """Owns the state of every transactional.id: its producer id, epoch, current transaction
    and the partitions it touched. Also holds the consumer offsets (in Kafka they live in the
    __consumer_offsets topic and become visible with the COMMIT marker)."""

    def __init__(self):
        self.ids: Dict[str, Dict] = {}
        self.next_pid = 1
        self.offsets: Dict[str, int] = {}                   # committed group offsets

    def init_producer(self, tid: str) -> Tuple[int, int]:
        st = self.ids.get(tid)
        if st is None:
            st = {"pid": self.next_pid, "epoch": 0, "txn": 0, "parts": set(), "offsets": {},
                  "ongoing": False}
            self.next_pid += 1
            self.ids[tid] = st
        else:
            if st["ongoing"]:
                self._end(st, "ABORT")                      # roll back the predecessor's work
            st["epoch"] += 1                                # ... and fence it
        return st["pid"], st["epoch"]

    def check(self, tid: str, epoch: int) -> Dict:
        st = self.ids[tid]
        if epoch != st["epoch"]:
            raise ProducerFenced(f"{tid}: epoch {epoch} < current {st['epoch']}")
        return st

    def _end(self, st: Dict, control: str) -> None:
        for log in st["parts"]:
            log.write_marker(st["pid"], st["txn"], control)
        if control == "COMMIT":
            self.offsets.update(st["offsets"])
        st.update(parts=set(), offsets={}, ongoing=False, txn=st["txn"] + 1)

    def end_txn(self, tid: str, epoch: int, commit: bool) -> None:
        self._end(self.check(tid, epoch), "COMMIT" if commit else "ABORT")


class TransactionalProducer:
    def __init__(self, coord: TxnCoordinator, tid: str):
        self.coord, self.tid = coord, tid
        self.pid, self.epoch = coord.init_producer(tid)

    def begin(self) -> None:
        self.coord.check(self.tid, self.epoch)["ongoing"] = True

    def send(self, log: TxnLog, value: str) -> None:
        st = self.coord.check(self.tid, self.epoch)
        st["parts"].add(log)                                # AddPartitionsToTxn
        log.append(value, self.pid, st["txn"])

    def send_offsets(self, group: str, offset: int) -> None:
        self.coord.check(self.tid, self.epoch)["offsets"][group] = offset

    def commit(self) -> None:
        self.coord.end_txn(self.tid, self.epoch, commit=True)

    def abort(self) -> None:
        self.coord.end_txn(self.tid, self.epoch, commit=False)


def transform(value: str) -> str:
    return value.upper()


def maybe_crash(rng: random.Random, p: float) -> None:
    if rng.random() < p:
        raise Crash()


def run_pipeline(transactional: bool, n: int = 300, batch: int = 7, p_crash: float = 0.05,
                 seed: int = 0) -> Dict[str, object]:
    """Consume `input`, write transform(value) to `output`, commit the input offset. Crash at
    random points; a restarted instance resumes from the committed offset."""
    rng = random.Random(seed)
    inp, out = TxnLog("input"), TxnLog("output")
    for i in range(n):
        inp.append(f"msg-{i}")
    coord = TxnCoordinator()
    crashes = 0
    group = "uppercaser"
    while coord.offsets.get(group, 0) < n:
        producer = TransactionalProducer(coord, "uppercaser-0") if transactional else None
        try:
            while coord.offsets.get(group, 0) < n:
                pos = coord.offsets.get(group, 0)
                records = inp.read(pos)[:batch]
                if transactional:
                    producer.begin()
                for r in records:
                    if transactional:
                        producer.send(out, transform(r.value))
                    else:
                        out.append(transform(r.value))
                    maybe_crash(rng, p_crash)
                new_pos = records[-1].offset + 1
                if transactional:
                    producer.send_offsets(group, new_pos)
                    maybe_crash(rng, p_crash)
                    producer.commit()
                else:
                    maybe_crash(rng, p_crash)
                    coord.offsets[group] = new_pos
        except Crash:
            crashes += 1
    expected = [transform(f"msg-{i}") for i in range(n)]
    got = out.values("read_committed")
    return {"expected": expected, "committed_output": got,
            "uncommitted_output": out.values("read_uncommitted"), "crashes": crashes,
            "exact": got == expected, "duplicates": len(got) - len(set(got))}


def zombie_scenario(fencing: bool) -> Dict[str, object]:
    """Instance A starts a transaction for msg-0..2 and stalls (a long GC pause). The group
    gives its work to instance B, which processes the same batch. Then A wakes up and tries to
    finish. With a shared transactional.id, B's init_producer aborted A's transaction and bumped
    the epoch, so A is fenced. With a fresh id per instance (no fencing), A's commit succeeds."""
    inp, out = TxnLog("input"), TxnLog("output")
    for i in range(3):
        inp.append(f"msg-{i}")
    coord = TxnCoordinator()
    a = TransactionalProducer(coord, "worker-0")
    a.begin()
    a.send(out, transform("msg-0"))
    b = TransactionalProducer(coord, "worker-0" if fencing else "worker-0-instance-b")
    b.begin()
    for r in inp.read(0):
        b.send(out, transform(r.value))
    b.send_offsets("g", 3)
    b.commit()
    fenced = False
    try:
        for v in ("msg-1", "msg-2"):
            a.send(out, transform(v))
        a.send_offsets("g", 3)
        a.commit()
    except ProducerFenced:
        fenced = True
    return {"fenced": fenced, "output": out.values("read_committed")}


def main() -> None:
    print("Read-process-write, 300 messages, batches of 7, 5% crash at each step:")
    for tx in (False, True):
        r = run_pipeline(tx, seed=4)
        print(f"  transactional={tx!s:5s}: {r['crashes']:2d} crashes, read_committed output "
              f"{len(r['committed_output'])} records ({r['duplicates']} duplicates), exactly "
              f"the input once each: {r['exact']}; read_uncommitted sees "
              f"{len(r['uncommitted_output'])}")
    print("\nZombie instance wakes up after being replaced:")
    for fencing in (True, False):
        z = zombie_scenario(fencing)
        print(f"  shared transactional.id={fencing!s:5s}: zombie fenced: {z['fenced']!s:5s} "
              f"committed output {z['output']}")
    log = TxnLog("demo")
    log.append("a")
    log.append("b", pid=7, txn=0)
    log.append("c")
    print(f"\nLSO with an open transaction at offset 1: LSO = {log.last_stable_offset()}, "
          f"read_committed sees {log.values()} (blocked behind it), read_uncommitted sees "
          f"{log.values('read_uncommitted')}")


if __name__ == "__main__":
    main()
