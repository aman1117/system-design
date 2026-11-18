"""
Two-phase commit (2PC) from scratch, with crashes: atomic commit across participants, the
presumed-abort optimization, recovery from durable logs, and the reason 2PC is called a
*blocking* protocol.

Phase 1: the coordinator sends PREPARE; each participant either votes NO (and aborts) or
forces a "prepared" record to its log, keeps its locks, and votes YES. From that moment it has
given up the right to decide alone. Phase 2: if every vote is YES the coordinator forces
"commit" to its log *before* telling anyone (that log write is the commit point), then sends
COMMIT; otherwise ABORT. With presumed abort, a coordinator that finds no decision in its log
after a crash answers ABORT.

If the coordinator dies after the participants voted YES and before they hear the decision,
they are stuck holding locks until it comes back: they cannot commit (someone may have voted
NO) and cannot abort (the coordinator may have logged COMMIT and told someone). The
cooperative termination protocol (ask the other participants) helps only if one of them knows
the outcome or has not voted. The real fix is to make the coordinator itself fault-tolerant by
replicating its log with consensus (Spanner, CockroachDB): then "the coordinator is down" lasts
one leader election.

Run:
    python consensus/two_pc.py
"""
from __future__ import annotations

import random
from dataclasses import dataclass
from typing import Dict, List, Optional

from raft import Sim

TIMEOUT = 50.0   # ms a participant waits before acting on silence


@dataclass
class Msg:
    kind: str            # PREPARE VOTE DECISION ACK QUERY ANSWER PEER_QUERY PEER_ANSWER
    src: str
    value: Optional[str] = None   # "yes"/"no" for votes; "commit"/"abort"/None for decisions


class Net:
    """Reliable but slow delivery to live nodes; messages to a crashed node are lost."""

    def __init__(self, sim: Sim, rng: random.Random):
        self.sim, self.rng, self.nodes = sim, rng, {}

    def send(self, dst: str, msg: Msg) -> None:
        self.sim.after(self.rng.uniform(1.0, 5.0), self._deliver, dst, msg)

    def _deliver(self, dst: str, msg: Msg) -> None:
        node = self.nodes[dst]
        if not node.crashed:
            node.receive(msg)


class Coordinator:
    def __init__(self, sim: Sim, net: Net, participants: List[str], log_before_send=True,
                 crash_point: Optional[str] = None, downtime=0.0):
        self.sim, self.net, self.parts = sim, net, participants
        self.log_before_send = log_before_send   # False = the classic bug (negative control)
        self.crash_point, self.downtime = crash_point, downtime   # scripted crash for demos
        self.log: List[str] = []                  # durable
        self.crashed = False
        self.votes: Dict[str, str] = {}
        self.acks: set = set()
        self.decision: Optional[str] = None
        self.gen = 0
        net.nodes["C"] = self

    def start(self) -> None:
        for p in self.parts:
            self.net.send(p, Msg("PREPARE", "C"))
        self.sim.after(3 * TIMEOUT, self._vote_timeout, self.gen)

    def _vote_timeout(self, gen: int) -> None:
        if gen == self.gen and not self.crashed and self.decision is None:
            self.decide("abort")   # a participant is slow or dead: abort is always allowed

    def _scripted_crash(self, point: str) -> bool:
        if self.crash_point != point:
            return False
        self.crash_point = None
        self.crash()
        self.sim.after(self.downtime, self.recover)
        return True

    def receive(self, m: Msg) -> None:
        if m.kind == "VOTE" and self.decision is None:
            self.votes[m.src] = m.value
            if m.value == "no":
                self.decide("abort")
            elif len(self.votes) == len(self.parts):
                if self._scripted_crash("before_decision"):
                    return   # every participant is prepared; nobody knows the outcome
                self.decide("commit")
        elif m.kind == "ACK":
            self.acks.add(m.src)
            if self.acks == set(self.parts) and "end" not in self.log:
                self.log.append("end")
        elif m.kind == "QUERY" and self.decision is not None:
            self.net.send(m.src, Msg("ANSWER", "C", self.decision))

    def decide(self, decision: str) -> None:
        self.decision = decision
        if decision == "commit" and not self.log_before_send:
            self._send_decision()                 # BUG: tells participants first ...
            self.sim.after(2.0, self._late_log)   # ... and logs a moment later
            return
        if decision == "commit":
            self.log.append("commit")             # the commit point: forced to disk first
            if self._scripted_crash("after_commit_logged"):
                return                            # decided, but only the log knows
        self._send_decision()

    def _late_log(self) -> None:
        if not self.crashed:
            self.log.append("commit")

    def _send_decision(self) -> None:
        for i, p in enumerate(self.parts):
            self.net.send(p, Msg("DECISION", "C", self.decision))
            if i == 0 and self._scripted_crash("after_first_send"):
                return   # only P1 will learn the outcome from the coordinator

    def crash(self) -> None:
        self.crashed = True
        self.gen += 1

    def recover(self) -> None:
        """Volatile state is gone; the log says what happened."""
        self.crashed = False
        self.votes, self.acks = {}, set()
        # Presumed abort: no commit record in the log means the transaction aborted.
        self.decision = "commit" if "commit" in self.log else "abort"
        if "end" not in self.log:
            self._send_decision()


class Participant:
    def __init__(self, name: str, sim: Sim, net: Net, peers: List[str], vote_yes: bool,
                 cooperative=False, impatient=False):
        self.name, self.sim, self.net, self.peers = name, sim, net, peers
        self.vote_yes, self.cooperative, self.impatient = vote_yes, cooperative, impatient
        self.log: List[str] = []    # durable: "prepared", "commit", "abort"
        self.crashed = False
        self.gen = 0
        self.prepared_at: Optional[float] = None
        self.decided_at: Optional[float] = None
        net.nodes[name] = self

    @property
    def state(self) -> str:
        for rec in ("commit", "abort"):
            if rec in self.log:
                return rec
        return "prepared" if "prepared" in self.log else "init"

    def start(self) -> None:
        self._arm()

    def _arm(self) -> None:
        self.gen += 1
        self.sim.after(TIMEOUT, self._on_timeout, self.gen)

    def _on_timeout(self, gen: int) -> None:
        if gen != self.gen or self.crashed:
            return
        if self.state == "init":
            self._finish("abort")              # never voted: free to abort unilaterally
        elif self.state == "prepared":
            if self.impatient:
                self._finish("abort")          # BUG: a prepared participant gave up its vote
                return
            self.net.send("C", Msg("QUERY", self.name))
            if self.cooperative:
                for p in self.peers:
                    self.net.send(p, Msg("PEER_QUERY", self.name))
            self._arm()

    def receive(self, m: Msg) -> None:
        if m.kind == "PREPARE":
            if self.state == "init" and self.vote_yes:
                self.log.append("prepared")    # forced before voting YES
                self.prepared_at = self.sim.now
                self.net.send("C", Msg("VOTE", self.name, "yes"))
                self._arm()
            elif self.state == "init":
                self._finish("abort")
                self.net.send("C", Msg("VOTE", self.name, "no"))
            elif self.state == "prepared":
                self.net.send("C", Msg("VOTE", self.name, "yes"))
        elif m.kind in ("DECISION", "ANSWER", "PEER_ANSWER") and m.value is not None:
            if self.state in ("init", "prepared"):
                self._finish(m.value)
            if m.kind == "DECISION":
                self.net.send("C", Msg("ACK", self.name))
        elif m.kind == "PEER_QUERY":
            if self.state == "init":
                self._finish("abort")           # promise never to vote YES: the txn aborts
            reply = self.state if self.state in ("commit", "abort") else None
            self.net.send(m.src, Msg("PEER_ANSWER", self.name, reply))

    def _finish(self, decision: str) -> None:
        if self.state in ("commit", "abort"):
            return
        self.log.append(decision)
        self.decided_at = self.sim.now
        self.gen += 1

    def crash(self) -> None:
        self.crashed = True
        self.gen += 1

    def recover(self) -> None:
        self.crashed = False
        if self.state in ("init", "prepared"):
            self._arm()   # prepared: still bound by its YES vote; keep asking


def run_transaction(seed: int, n=3, p_no=0.1, coord_crash=True, downtime=(50.0, 2000.0),
                    part_crash=0.2, cooperative=False, impatient=False, log_before_send=True,
                    horizon=20_000.0) -> dict:
    """One transaction with random votes and random crash times. Returns the outcome."""
    rng = random.Random(seed)
    sim = Sim()
    net = Net(sim, random.Random(rng.random()))
    names = [f"P{i + 1}" for i in range(n)]
    parts = [Participant(nm, sim, net, [x for x in names if x != nm], rng.random() >= p_no,
                         cooperative, impatient) for nm in names]
    coord = Coordinator(sim, net, names, log_before_send)
    for p in parts:
        p.start()
    coord.start()
    down = 0.0
    if coord_crash:
        down = rng.uniform(*downtime)
        t_crash = rng.uniform(0.0, 25.0)
        sim.at(t_crash, coord.crash)
        sim.at(t_crash + down, coord.recover)
    for p in parts:
        if rng.random() < part_crash:
            t = rng.uniform(0.0, 25.0)
            sim.at(t, p.crash)
            sim.at(t + rng.uniform(10.0, 500.0), p.recover)
    sim.run_until(horizon)
    states = [p.state for p in parts]
    held = [(p.decided_at if p.decided_at is not None else horizon) - p.prepared_at
            for p in parts if p.prepared_at is not None]
    return {
        "states": states,
        "atomic": not ("commit" in states and "abort" in states),
        "valid": not ("commit" in states and not all(p.vote_yes for p in parts)),
        "undecided": sum(s in ("init", "prepared") for s in states),
        "lock_hold_ms": max(held) if held else 0.0,
        "downtime": down,
        "all_yes": all(p.vote_yes for p in parts),
    }


def blocking_demo(crash_point: str, downtime: float, cooperative=False, n=3) -> dict:
    """Every participant votes YES; the coordinator crashes at a scripted point and is down
    for `downtime` ms. How long do the participants hold their locks?"""
    sim = Sim()
    net = Net(sim, random.Random(0))
    names = [f"P{i + 1}" for i in range(n)]
    parts = [Participant(nm, sim, net, [x for x in names if x != nm], True, cooperative)
             for nm in names]
    Coordinator(sim, net, names, crash_point=crash_point, downtime=downtime).start()
    for p in parts:
        p.start()
    sim.run_until(downtime + 5_000.0)
    return {"states": [p.state for p in parts],
            "lock_hold_ms": max(p.decided_at - p.prepared_at for p in parts)}


def main():
    print("Blocking: all 3 participants vote YES, the coordinator crashes for 1,000 ms:")
    for point in ("before_decision", "after_commit_logged", "after_first_send"):
        for coop in (False, True):
            r = blocking_demo(point, 1000.0, cooperative=coop)
            print(f"  crash {point:20s} cooperative={coop!s:5s}  -> {r['states']}, "
                  f"locks held {r['lock_hold_ms']:.0f} ms")
    print()
    print("2PC, 3 participants, coordinator crashes at a random moment (down 50-2000 ms),")
    print("participants crash 20% of the time, 10% NO votes. 2,000 transactions each:\n")
    variants = [("correct 2PC", {}),
                ("+ cooperative termination", {"cooperative": True}),
                ("BUG: prepared participant times out and aborts", {"impatient": True}),
                ("BUG: send COMMIT before logging it", {"log_before_send": False})]
    for name, kw in variants:
        runs = [run_transaction(s, **kw) for s in range(2000)]
        mixed = sum(not r["atomic"] for r in runs)
        commits = sum(r["states"].count("commit") == 3 for r in runs)
        holds = sorted(r["lock_hold_ms"] for r in runs)
        print(f"  {name:48s} mixed outcomes {mixed:4d}   all-commit {commits:4d}   "
              f"lock hold p50 {holds[1000]:6.0f} ms  p99 {holds[1980]:6.0f} ms")


if __name__ == "__main__":
    main()
