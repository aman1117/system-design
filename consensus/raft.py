"""
Raft from scratch: leader election, log replication, commit, snapshots and a replicated
key-value store, on a deterministic simulated network that delays, drops, duplicates and
reorders messages, cuts links (partitions) and crashes/restarts servers.

The key idea (Ongaro & Ousterhout, "In Search of an Understandable Consensus Algorithm",
USENIX ATC 2014): one leader per term appends client commands to its log and replicates them;
an entry is committed once a majority stores it. Two rules make that safe across leader changes:
  - the election restriction: a server votes only for a candidate whose log is at least as
    up-to-date as its own, so every new leader already holds every committed entry;
  - a leader commits only entries from its *current* term by counting replicas (Figure 8);
    older entries become committed indirectly, when a later entry commits.

Every rule of the paper's Figure 2 is here (search for "Fig. 2"), plus InstallSnapshot
(Figure 13), client sessions for exactly-once commands, and three read paths: through the log,
ReadIndex, and leader leases (plus an unsafe "local" read used as a negative control).
`SafetyMonitor` checks the paper's safety properties on every step. Time is simulated (ms).

Run:
    python consensus/raft.py            (a 5-server cluster under faults, with statistics)
"""
from __future__ import annotations

import heapq
import random
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Tuple

from linearizability import Op   # one client operation in a history: [invoke, response]

FOLLOWER, CANDIDATE, LEADER = "follower", "candidate", "leader"


# --------------------------------------------------------------------------- simulation


class Sim:
    """Discrete-event simulator: a clock in milliseconds and a heap of future callbacks."""

    def __init__(self):
        self.now = 0.0
        self._queue: list = []
        self._seq = 0  # tie-breaker: equal times run in scheduling order (determinism)

    def at(self, t: float, fn, *args) -> None:
        heapq.heappush(self._queue, (t, self._seq, fn, args))
        self._seq += 1

    def after(self, delay: float, fn, *args) -> None:
        self.at(self.now + delay, fn, *args)

    def run_until(self, t_end: float, stop=None) -> bool:
        """Run events up to t_end; return True early if stop() becomes true."""
        while self._queue and self._queue[0][0] <= t_end:
            t, _, fn, args = heapq.heappop(self._queue)
            self.now = t
            fn(*args)
            if stop is not None and stop():
                return True
        self.now = max(self.now, t_end)
        return False


ENTRY_BYTES = 100   # payload of one log entry on the wire (bandwidth model)
HEADER_BYTES = 60   # fixed size of every RPC


class Network:
    """Unreliable network. Each message gets an independent random delay, so messages are
    reordered; it can be dropped, duplicated, or blocked by a cut link. Optional per-sender
    uplink bandwidth (bytes/ms) serializes a node's outgoing messages, so fan-out costs time."""

    def __init__(self, sim: Sim, rng: random.Random, delay=(1.0, 10.0), drop=0.0,
                 duplicate=0.0, long_delay=0.0, delay_fn=None, bandwidth=None):
        self.sim, self.rng = sim, rng
        self.delay, self.drop, self.duplicate, self.long_delay = delay, drop, duplicate, long_delay
        self.delay_fn, self.bandwidth = delay_fn, bandwidth
        self.endpoints: Dict[str, Any] = {}
        self.cut_links: set = set()
        self.uplink_free: Dict[str, float] = {}
        self.trace: Optional[list] = None   # (time, src, dst, msg, event) for the visual
        self.stats = {"sent": 0, "delivered": 0, "dropped": 0, "duplicated": 0}

    def register(self, name: str, endpoint) -> None:
        self.endpoints[name] = endpoint

    def cut(self, a: str, b: str) -> None:
        self.cut_links.add((a, b))
        self.cut_links.add((b, a))

    def partition(self, *groups) -> None:
        """Only nodes in the same group can talk; endpoints in no group reach everyone."""
        self.heal()
        for i, g in enumerate(groups):
            for h in groups[i + 1:]:
                for a in g:
                    for b in h:
                        self.cut(a, b)

    def heal(self) -> None:
        self.cut_links.clear()

    def send(self, src: str, dst: str, msg) -> None:
        self.stats["sent"] += 1
        if (src, dst) in self.cut_links or (self.drop and self.rng.random() < self.drop):
            self.stats["dropped"] += 1
            self._log(src, dst, msg, "drop")
            return
        self.sim.after(self._delay(src, dst, msg), self._deliver, src, dst, msg)
        if self.duplicate and self.rng.random() < self.duplicate:
            self.stats["duplicated"] += 1
            self.sim.after(self._delay(src, dst, msg), self._deliver, src, dst, msg)

    def _delay(self, src: str, dst: str, msg) -> float:
        if self.delay_fn is not None:
            d = self.delay_fn(src, dst, self.rng)
        else:
            d = self.rng.uniform(*self.delay)
            if self.long_delay and self.rng.random() < self.long_delay:
                d += self.rng.uniform(50.0, 200.0)   # a straggler: reorders badly
        if self.bandwidth:
            size = HEADER_BYTES + ENTRY_BYTES * len(getattr(msg, "entries", ()))
            start = max(self.sim.now, self.uplink_free.get(src, 0.0))
            self.uplink_free[src] = start + size / self.bandwidth
            d += self.uplink_free[src] - self.sim.now
        return d

    def _deliver(self, src: str, dst: str, msg) -> None:
        endpoint = self.endpoints[dst]
        if (src, dst) in self.cut_links or endpoint.crashed:
            self.stats["dropped"] += 1
            self._log(src, dst, msg, "lost")
            return
        self.stats["delivered"] += 1
        self._log(src, dst, msg, "deliver")
        endpoint.receive(src, msg)

    def _log(self, src, dst, msg, event) -> None:
        if self.trace is not None:
            self.trace.append((self.sim.now, src, dst, msg, event))


# --------------------------------------------------------------------------- messages


@dataclass(frozen=True)
class Entry:
    term: int
    command: Optional[tuple]   # (client, seq, op, key, a, b) or None for a leader's no-op


@dataclass
class RequestVote:
    term: int
    candidate: str
    last_log_index: int
    last_log_term: int


@dataclass
class RequestVoteReply:
    term: int
    granted: bool


@dataclass
class AppendEntries:
    term: int
    leader: str
    prev_index: int
    prev_term: int
    entries: tuple
    leader_commit: int
    round: int        # heartbeat round, echoed back: confirms leadership for ReadIndex
    sent_at: float    # echoed back: the start of a leader lease


@dataclass
class AppendEntriesReply:
    term: int
    success: bool
    match: int        # on success: the follower's log matches the leader's up to here
    hint: int         # on failure: where the leader should retry (fast log backtracking)
    round: int
    sent_at: float


@dataclass
class InstallSnapshot:
    term: int
    leader: str
    last_index: int
    last_term: int
    state: tuple
    round: int
    sent_at: float


@dataclass
class InstallSnapshotReply:
    term: int
    match: int
    round: int
    sent_at: float


@dataclass
class ClientRequest:
    client: str
    seq: int
    op: tuple   # ("put", key, value, None) | ("get", key, None, None) | ("cas", key, old, new)


@dataclass
class ClientReply:
    seq: int
    ok: bool
    result: Any
    leader_hint: Optional[str]


# --------------------------------------------------------------------------- state machine


class KVStore:
    """The replicated state machine: a dict, plus client sessions so that a command retried
    by a client is applied once (Raft dissertation section 6.3)."""

    def __init__(self, state: Optional[tuple] = None):
        data, sessions = state if state is not None else ({}, {})
        self.data: Dict[str, Any] = dict(data)
        self.sessions: Dict[str, Tuple[int, Any]] = dict(sessions)

    def apply(self, command: Optional[tuple]):
        if command is None:
            return None
        client, seq, op, key, a, b = command
        last = self.sessions.get(client)
        if last is not None and seq <= last[0]:
            return last[1] if seq == last[0] else None   # duplicate: answer from the session
        result = self.execute(op, key, a, b)
        self.sessions[client] = (seq, result)
        return result

    def execute(self, op: str, key: str, a, b):
        if op == "put":
            self.data[key] = a
            return "ok"
        if op == "get":
            return self.data.get(key)
        if op == "cas":
            if self.data.get(key) == a:
                self.data[key] = b
                return True
            return False
        raise ValueError(op)

    def snapshot(self) -> tuple:
        return dict(self.data), dict(self.sessions)


# --------------------------------------------------------------------------- safety monitor


class SafetyMonitor:
    """Checks Raft's safety properties (paper Figure 3) as the simulation runs."""

    def __init__(self):
        self.leaders: Dict[int, str] = {}                  # term -> leader
        self.elected_at: Dict[int, float] = {}             # term -> simulated time of election
        self.committed: Dict[int, Tuple[Entry, int]] = {}  # index -> (entry, term it committed in)
        self.applied: Dict[int, Optional[tuple]] = {}      # index -> command
        self.violations: List[str] = []

    def on_leader(self, node: "RaftNode") -> None:
        term = node.current_term
        prev = self.leaders.get(term)
        if prev is not None and prev != node.id:
            self.violations.append(f"Election Safety: {prev} and {node.id} both lead term {term}")
        self.leaders[term] = node.id
        self.elected_at[term] = node.sim.now
        for index, (entry, commit_term) in self.committed.items():
            if commit_term < term and index > node.snap_index and node.entry(index) != entry:
                self.violations.append(
                    f"Leader Completeness: {node.id} (term {term}) lacks committed index {index}")

    def on_commit(self, node: "RaftNode", old: int, new: int) -> None:
        for index in range(max(old, node.snap_index) + 1, new + 1):
            entry = node.entry(index)
            prev = self.committed.get(index)
            if prev is None:
                self.committed[index] = (entry, node.current_term)
            elif prev[0] != entry:
                self.violations.append(f"Commit Safety: two different entries committed at {index}")
            elif node.current_term < prev[1]:
                self.committed[index] = (entry, node.current_term)

    def on_truncate(self, node: "RaftNode", index: int) -> None:
        prev = self.committed.get(index)
        if prev is not None and node.entry(index) == prev[0]:
            self.violations.append(f"{node.id} overwrote committed entry at index {index}")

    def on_apply(self, node: "RaftNode", index: int, entry: Entry) -> None:
        if index in self.applied and self.applied[index] != entry.command:
            self.violations.append(f"State Machine Safety: index {index} applied as two "
                                   f"different commands ({node.id})")
        self.applied[index] = entry.command


# --------------------------------------------------------------------------- the server


@dataclass
class RaftConfig:
    election_timeout: Tuple[float, float] = (150.0, 300.0)
    heartbeat: float = 50.0
    max_batch: int = 64          # entries per AppendEntries
    fsync: float = 0.0           # ms to make an append durable before acknowledging it
    snapshot_every: int = 0      # compact the log every N applied entries (0 = never)
    read_mode: str = "log"       # "log" | "readindex" | "lease" | "local" (unsafe)
    lease_fraction: float = 0.9  # lease = this x min election timeout (clock-drift margin)
    noop_on_elect: bool = True   # a new leader appends a no-op to commit its predecessors' entries
    # The safety rules. Switching one off is a negative control for the check.
    election_restriction: bool = True
    commit_only_current_term: bool = True
    persist_vote: bool = True


class RaftNode:
    def __init__(self, nid: str, ids: List[str], sim: Sim, net: Network, cfg: RaftConfig,
                 rng: random.Random, monitor: SafetyMonitor):
        self.id, self.peers = nid, [p for p in ids if p != nid]
        self.majority = len(ids) // 2 + 1
        self.sim, self.net, self.cfg, self.rng, self.monitor = sim, net, cfg, rng, monitor
        self.crashed = False
        # Persistent state (Fig. 2): survives crashes ("updated on stable storage before
        # responding to RPCs"; in this simulation every handler runs atomically).
        self.current_term = 0
        self.voted_for: Optional[str] = None
        self.log: List[Entry] = []      # entries snap_index+1 .. last_index
        self.snap_index, self.snap_term = 0, 0
        self.snap_state: tuple = ({}, {})
        self.timer_gen = 0
        self.stats = {"elections": 0, "snapshots_sent": 0, "snapshots_installed": 0}
        self._reset_volatile()

    # ---- log helpers (absolute 1-based indexes; the prefix up to snap_index is compacted)

    def last_index(self) -> int:
        return self.snap_index + len(self.log)

    def term_at(self, index: int) -> Optional[int]:
        if index == self.snap_index:
            return self.snap_term
        if index < self.snap_index or index > self.last_index():
            return None
        return self.log[index - self.snap_index - 1].term

    def entry(self, index: int) -> Optional[Entry]:
        if index <= self.snap_index or index > self.last_index():
            return None
        return self.log[index - self.snap_index - 1]

    def last_term(self) -> int:
        return self.term_at(self.last_index())

    # ---- lifecycle

    def _reset_volatile(self) -> None:
        self.state = FOLLOWER
        self.leader_id: Optional[str] = None
        self.commit_index = self.snap_index
        self.last_applied = self.snap_index
        self.kv = KVStore(self.snap_state)
        self.votes: set = set()
        self.next_index: Dict[str, int] = {}
        self.match_index: Dict[str, int] = {}
        self.persisted = self.last_index()   # the leader's own durable prefix
        self.inflight: Dict[str, float] = {}
        self.acked_round: Dict[str, int] = {}
        self.acked_sent_at: Dict[str, float] = {}
        self.round = 0
        self.pending_writes: Dict[int, Tuple[str, int]] = {}   # log index -> (client, seq)
        self.pending_reads: list = []
        self.last_heard = -1e18
        self.vote_blocked_until = -1e18

    def start(self) -> None:
        self._reset_election_timer()

    def crash(self) -> None:
        self.crashed = True
        self.timer_gen += 1          # every pending timer of this incarnation is now stale

    def restart(self) -> None:
        self.crashed = False
        if not self.cfg.persist_vote:
            self.voted_for = None    # BUG on purpose (negative control): forgets its vote
        self._reset_volatile()
        if self.cfg.read_mode == "lease":
            # A restarted server forgot when it last heard from a leader; it waits one minimum
            # election timeout before voting so that no live lease is violated.
            self.vote_blocked_until = self.sim.now + self.cfg.election_timeout[0]
        self._reset_election_timer()

    def receive(self, src: str, msg) -> None:
        _HANDLERS[type(msg)](self, src, msg)

    # ---- timers

    def _reset_election_timer(self) -> None:
        self.timer_gen += 1
        lo, hi = self.cfg.election_timeout
        self.sim.after(self.rng.uniform(lo, hi), self._on_election_timeout, self.timer_gen)

    def _on_election_timeout(self, gen: int) -> None:
        if gen != self.timer_gen or self.crashed or self.state == LEADER:
            return
        self.start_election()

    def _on_heartbeat(self, gen: int) -> None:
        if gen != self.timer_gen or self.crashed or self.state != LEADER:
            return
        self.broadcast()
        self.sim.after(self.cfg.heartbeat, self._on_heartbeat, gen)

    # ---- elections (Fig. 2, "Candidates" and "RequestVote RPC")

    def start_election(self) -> None:
        """Convert to candidate: increment currentTerm, vote for self, reset the election
        timer, send RequestVote RPCs to all other servers."""
        self.state = CANDIDATE
        self.current_term += 1
        self.voted_for = self.id
        self.leader_id = None
        self.votes = {self.id}
        self.stats["elections"] += 1
        self._reset_election_timer()
        msg = RequestVote(self.current_term, self.id, self.last_index(), self.last_term())
        for p in self.peers:
            self.net.send(self.id, p, msg)
        if len(self.votes) >= self.majority:
            self._become_leader()

    def _step_down(self, term: int) -> None:
        """All servers: if an RPC request or response contains term T > currentTerm: set
        currentTerm = T, convert to follower."""
        if term > self.current_term:
            self.current_term = term
            self.voted_for = None
        if self.state == LEADER:
            self._fail_pending()
        if self.state != FOLLOWER:
            self.state = FOLLOWER
            self._reset_election_timer()

    def _log_up_to_date(self, m: RequestVote) -> bool:
        """The election restriction (section 5.4.1): compare last terms, then lengths."""
        if not self.cfg.election_restriction:
            return True
        return (m.last_log_term, m.last_log_index) >= (self.last_term(), self.last_index())

    def _on_request_vote(self, src: str, m: RequestVote) -> None:
        """RequestVote receiver (Fig. 2): adopt a higher term, then grant iff m.term ==
        currentTerm, votedFor in (None, candidate) and _log_up_to_date(m); on a grant persist
        votedFor and reset the election timer. Always replies RequestVoteReply(term, granted).
        Lease mode: ignore it while a leader was heard within a minimum election timeout.
        README sections 5 and 7; graded by check sections 1-4 (Election Safety, Leader
        Completeness, the election-restriction negative control)."""
        if m.term > self.current_term:
            if self.cfg.read_mode == "lease" and (
                    self.state == LEADER
                    or self.sim.now - self.last_heard < self.cfg.election_timeout[0]
                    or self.sim.now < self.vote_blocked_until):
                return   # a leader is (probably) alive: ignore, so that its lease stays valid
            self._step_down(m.term)
        granted = (m.term == self.current_term
                   and self.voted_for in (None, m.candidate)
                   and self._log_up_to_date(m))
        if granted:
            self.voted_for = m.candidate
            self._reset_election_timer()
        self.net.send(self.id, src, RequestVoteReply(self.current_term, granted))

    def _on_request_vote_reply(self, src: str, m: RequestVoteReply) -> None:
        if m.term > self.current_term:
            self._step_down(m.term)
            return
        if self.state != CANDIDATE or m.term != self.current_term or not m.granted:
            return
        self.votes.add(src)
        if len(self.votes) >= self.majority:
            self._become_leader()

    def _become_leader(self) -> None:
        self.state = LEADER
        self.leader_id = self.id
        self.next_index = {p: self.last_index() + 1 for p in self.peers}
        self.match_index = {p: 0 for p in self.peers}
        self.persisted = self.last_index()
        self.inflight = {}
        self.acked_round = {p: 0 for p in self.peers}
        self.acked_sent_at = {p: -1e18 for p in self.peers}
        self.monitor.on_leader(self)
        if self.cfg.noop_on_elect:
            self._append(Entry(self.current_term, None))
        self.timer_gen += 1
        self.broadcast()
        self.sim.after(self.cfg.heartbeat, self._on_heartbeat, self.timer_gen)
        if not self.peers:
            self._advance_commit()

    # ---- replication (Fig. 2, "Leaders" and "AppendEntries RPC")

    def _append(self, entry: Entry) -> None:
        self.log.append(entry)
        if self.cfg.fsync:
            self.sim.after(self.cfg.fsync, self._on_local_fsync, self.last_index(),
                           self.current_term)
        else:
            self.persisted = self.last_index()

    def _on_local_fsync(self, index: int, term: int) -> None:
        if self.crashed or self.current_term != term or self.state != LEADER:
            return
        self.persisted = max(self.persisted, index)
        self._advance_commit()

    def broadcast(self) -> None:
        """One heartbeat round: AppendEntries (maybe empty) to every follower."""
        self.round += 1
        for p in self.peers:
            self._send_append(p)

    def _send_append(self, p: str) -> None:
        ni = self.next_index[p]
        self.inflight[p] = self.sim.now
        if ni <= self.snap_index:
            self.stats["snapshots_sent"] += 1
            self.net.send(self.id, p, InstallSnapshot(
                self.current_term, self.id, self.snap_index, self.snap_term, self.snap_state,
                self.round, self.sim.now))
            return
        start = ni - self.snap_index - 1
        entries = tuple(self.log[start:start + self.cfg.max_batch])
        self.net.send(self.id, p, AppendEntries(
            self.current_term, self.id, ni - 1, self.term_at(ni - 1), entries,
            self.commit_index, self.round, self.sim.now))

    def _replicate_now(self) -> None:
        for p in self.peers:
            sent = self.inflight.get(p)
            if sent is None or self.sim.now - sent >= self.cfg.heartbeat:
                self._send_append(p)

    def _accept_leader(self, m) -> bool:
        """Common prologue of AppendEntries and InstallSnapshot on the receiver."""
        if m.term < self.current_term:
            return False   # 1. Reply false if term < currentTerm
        if m.term > self.current_term or self.state != FOLLOWER:
            self._step_down(m.term)   # a candidate that hears from the leader steps down
        self.leader_id = m.leader
        self.last_heard = self.sim.now
        self._reset_election_timer()
        return True

    def _on_append_entries(self, src: str, m: AppendEntries) -> None:
        """AppendEntries receiver (Fig. 2 steps 1-5): reject a stale term; reject unless the
        log holds prev_index with prev_term (hint = first index of the conflicting term);
        truncate only at the first entry whose term differs (a delayed or duplicated RPC must
        never cut acknowledged entries), append the rest, set commitIndex = min(leaderCommit,
        last new index). Replies with match = prev_index + len(entries). README section 6;
        graded by check sections 1-3 (Log Matching, State Machine Safety, convergence)."""
        if not self._accept_leader(m):
            self.net.send(self.id, src, AppendEntriesReply(
                self.current_term, False, 0, 0, m.round, m.sent_at))
            return
        # 2. Reply false if log doesn't contain an entry at prevLogIndex whose term matches.
        if m.prev_index > self.last_index():
            self._reply_append(src, m, False, 0, self.last_index() + 1)
            return
        if m.prev_index >= self.snap_index and self.term_at(m.prev_index) != m.prev_term:
            bad_term, hint = self.term_at(m.prev_index), m.prev_index
            while hint - 1 > self.snap_index and self.term_at(hint - 1) == bad_term:
                hint -= 1   # skip the whole conflicting term in one round trip
            self._reply_append(src, m, False, 0, hint)
            return
        # 3./4. Delete conflicting entries and all that follow; append new ones. Entries that
        # already match are left alone: a delayed, reordered RPC must never truncate the log.
        index = m.prev_index
        for e in m.entries:
            index += 1
            if index <= self.snap_index:
                continue   # already compacted into the snapshot (and so committed)
            if index <= self.last_index():
                if self.term_at(index) == e.term:
                    continue
                self.monitor.on_truncate(self, index)
                del self.log[index - self.snap_index - 1:]
            self.log.append(e)
        last_new = m.prev_index + len(m.entries)
        # 5. If leaderCommit > commitIndex, set commitIndex = min(leaderCommit, last new entry).
        if m.leader_commit > self.commit_index:
            self._set_commit(min(m.leader_commit, last_new))
        self._reply_append(src, m, True, last_new, 0)

    def _reply_append(self, src, m, success, match, hint) -> None:
        reply = AppendEntriesReply(self.current_term, success, match, hint, m.round, m.sent_at)
        if success and m.entries and self.cfg.fsync:
            self.sim.after(self.cfg.fsync, self._send_if_alive, src, reply)
        else:
            self.net.send(self.id, src, reply)

    def _send_if_alive(self, dst, msg) -> None:
        if not self.crashed:
            self.net.send(self.id, dst, msg)

    def _on_append_reply(self, src: str, m: AppendEntriesReply) -> None:
        if m.term > self.current_term:
            self._step_down(m.term)
            return
        if self.state != LEADER or m.term != self.current_term:
            return   # a stale reply from an older term
        self._note_ack(src, m)
        if m.success:
            if m.match > self.match_index[src]:
                self.match_index[src] = m.match
            self.next_index[src] = max(self.next_index[src], self.match_index[src] + 1)
            self._advance_commit()
            if self.next_index[src] <= self.last_index():
                self._send_append(src)
        else:
            # Decrement nextIndex and retry, but never below what is known to match: replies
            # arrive reordered, so a stale failure must not undo progress.
            self.next_index[src] = max(self.match_index[src] + 1,
                                       min(self.next_index[src], m.hint))
            self._send_append(src)
        self._serve_reads()

    def _note_ack(self, src: str, m) -> None:
        self.inflight.pop(src, None)
        self.acked_round[src] = max(self.acked_round[src], m.round)
        self.acked_sent_at[src] = max(self.acked_sent_at[src], m.sent_at)

    def _advance_commit(self) -> None:
        """If there exists an N > commitIndex such that a majority of matchIndex[i] >= N, and
        log[N].term == currentTerm: set commitIndex = N (Fig. 2)."""
        matches = sorted([self.persisted] + list(self.match_index.values()), reverse=True)
        n = matches[self.majority - 1]   # the highest index stored on a majority
        if n <= self.commit_index:
            return
        if self.cfg.commit_only_current_term and self.term_at(n) != self.current_term:
            return   # Figure 8: never commit an older term's entry by counting replicas
        self._set_commit(n)

    def _set_commit(self, n: int) -> None:
        old = self.commit_index
        if n <= old:
            return
        self.commit_index = n
        self.monitor.on_commit(self, old, n)
        self._apply()

    def _apply(self) -> None:
        """If commitIndex > lastApplied: increment lastApplied, apply log[lastApplied]."""
        while self.last_applied < self.commit_index:
            self.last_applied += 1
            e = self.entry(self.last_applied)
            result = self.kv.apply(e.command)
            self.monitor.on_apply(self, self.last_applied, e)
            waiting = self.pending_writes.pop(self.last_applied, None)
            if waiting is not None and self.state == LEADER:
                client, seq = waiting
                if e.command is not None and e.command[:2] == (client, seq):
                    self.net.send(self.id, client, ClientReply(seq, True, result, self.id))
        if self.cfg.snapshot_every and \
                self.last_applied - self.snap_index >= self.cfg.snapshot_every:
            self._take_snapshot()
        self._serve_reads()

    # ---- log compaction (Figure 13, InstallSnapshot)

    def _take_snapshot(self) -> None:
        keep_from = self.last_applied - self.snap_index
        self.snap_term = self.term_at(self.last_applied)
        self.log = self.log[keep_from:]
        self.snap_index = self.last_applied
        self.snap_state = self.kv.snapshot()

    def _on_install_snapshot(self, src: str, m: InstallSnapshot) -> None:
        if not self._accept_leader(m):
            self.net.send(self.id, src, InstallSnapshotReply(self.current_term, 0, m.round,
                                                             m.sent_at))
            return
        if m.last_index > self.snap_index:
            if self.term_at(m.last_index) == m.last_term:
                self.log = self.log[m.last_index - self.snap_index:]   # keep the suffix
            else:
                self.log = []                                           # discard everything
            self.snap_index, self.snap_term, self.snap_state = m.last_index, m.last_term, m.state
            if self.last_applied < m.last_index:
                self.kv = KVStore(m.state)
                self.last_applied = m.last_index
            self.commit_index = max(self.commit_index, m.last_index)
            self.stats["snapshots_installed"] += 1
            self._apply()
        self.net.send(self.id, src, InstallSnapshotReply(self.current_term, m.last_index,
                                                         m.round, m.sent_at))

    def _on_install_snapshot_reply(self, src: str, m: InstallSnapshotReply) -> None:
        if m.term > self.current_term:
            self._step_down(m.term)
            return
        if self.state != LEADER or m.term != self.current_term:
            return
        self._note_ack(src, m)
        self.match_index[src] = max(self.match_index[src], m.match)
        self.next_index[src] = max(self.next_index[src], self.match_index[src] + 1)
        self._advance_commit()
        if self.next_index[src] <= self.last_index():
            self._send_append(src)
        self._serve_reads()

    # ---- clients: writes go through the log; reads take one of four paths

    def _on_client_request(self, src: str, m: ClientRequest) -> None:
        if self.state != LEADER:
            self.net.send(self.id, src, ClientReply(m.seq, False, None, self.leader_id))
            return
        op = m.op
        if op[0] == "get" and self.cfg.read_mode != "log":
            self._read(src, m)
            return
        self._append(Entry(self.current_term, (m.client, m.seq) + tuple(op)))
        self.pending_writes[self.last_index()] = (m.client, m.seq)
        self._replicate_now()
        if not self.peers:
            self._advance_commit()

    def propose(self, command: tuple) -> int:
        """Leader only: append a command and start replicating it; returns its log index."""
        self._append(Entry(self.current_term, command))
        self._replicate_now()
        return self.last_index()

    def _committed_in_term(self) -> bool:
        return self.term_at(self.commit_index) == self.current_term

    def _lease_valid(self) -> bool:
        acks = sorted([self.sim.now] + list(self.acked_sent_at.values()), reverse=True)
        lease_start = acks[self.majority - 1]   # a majority acknowledged a message sent then
        return self.sim.now < lease_start + self.cfg.lease_fraction * self.cfg.election_timeout[0]

    def _read(self, src: str, m: ClientRequest) -> None:
        key, mode = m.op[1], self.cfg.read_mode
        if mode == "local":   # UNSAFE: a deposed leader that doesn't know it serves stale data
            self.net.send(self.id, src, ClientReply(m.seq, True, self.kv.data.get(key), self.id))
            return
        if not self._committed_in_term():
            # The leader does not yet know the latest commit point: retry shortly.
            self.net.send(self.id, src, ClientReply(m.seq, False, None, self.id))
            return
        if mode == "lease" and self._lease_valid():
            self.net.send(self.id, src, ClientReply(m.seq, True, self.kv.data.get(key), self.id))
            return
        # ReadIndex (dissertation 6.4): remember commitIndex, confirm leadership with a fresh
        # heartbeat round acknowledged by a majority, wait until applied, then answer.
        self.pending_reads.append((self.commit_index, self.round + 1, src, m))
        self.broadcast()

    def _serve_reads(self) -> None:
        if not self.pending_reads or self.state != LEADER:
            return
        rounds = sorted([self.round] + list(self.acked_round.values()), reverse=True)
        confirmed = rounds[self.majority - 1]
        still = []
        for read_index, rnd, src, m in self.pending_reads:
            if rnd <= confirmed and self.last_applied >= read_index:
                self.net.send(self.id, src,
                              ClientReply(m.seq, True, self.kv.data.get(m.op[1]), self.id))
            else:
                still.append((read_index, rnd, src, m))
        self.pending_reads = still

    def _fail_pending(self) -> None:
        """On losing leadership, tell waiting clients to retry elsewhere. A write may still
        commit later; the client's retry is deduplicated by its session."""
        for client, seq in self.pending_writes.values():
            self.net.send(self.id, client, ClientReply(seq, False, None, None))
        for _, _, src, m in self.pending_reads:
            self.net.send(self.id, src, ClientReply(m.seq, False, None, None))
        self.pending_writes, self.pending_reads = {}, []


_HANDLERS = {
    RequestVote: RaftNode._on_request_vote,
    RequestVoteReply: RaftNode._on_request_vote_reply,
    AppendEntries: RaftNode._on_append_entries,
    AppendEntriesReply: RaftNode._on_append_reply,
    InstallSnapshot: RaftNode._on_install_snapshot,
    InstallSnapshotReply: RaftNode._on_install_snapshot_reply,
    ClientRequest: RaftNode._on_client_request,
}


# --------------------------------------------------------------------------- clients


class Client:
    """A closed-loop client: one outstanding operation, retried (same session seq number) on
    other servers until it succeeds or its deadline passes, then abandoned as indeterminate."""

    def __init__(self, cid: str, cluster: "Cluster", rng: random.Random, keys=("x", "y"),
                 retry=60.0, deadline=1200.0, think=(0.0, 20.0), stop_at=float("inf"),
                 servers=None, mix=(0.4, 0.8)):
        self.id, self.cluster, self.rng = cid, cluster, rng
        self.keys, self.retry, self.deadline, self.think = keys, retry, deadline, think
        self.stop_at, self.mix = stop_at, mix
        self.servers = list(servers or cluster.ids)
        self.crashed = False
        self.seq = 0
        self.pending: Optional[Op] = None
        self.op: tuple = ()
        self.gen = 0
        self.target = rng.choice(self.servers)
        self.done: List[Op] = []
        cluster.net.register(cid, self)

    def start(self, delay=0.0) -> None:
        self.cluster.sim.after(delay + self.rng.uniform(*self.think), self._next)

    def _next(self) -> None:
        sim = self.cluster.sim
        if sim.now >= self.stop_at:
            return
        key = self.rng.choice(self.keys)
        r = self.rng.random()
        if r < self.mix[0]:
            self.op = ("get", key, None, None)
        elif r < self.mix[1]:
            self.op = ("put", key, self.cluster.unique_value(), None)
        else:
            old = self.cluster.recent_value(key, self.rng)
            self.op = ("cas", key, old, self.cluster.unique_value())
        self.seq += 1
        self.pending = Op(self.id, self.op[0], key, self.op[2], self.op[3], sim.now)
        self.cluster.history.append(self.pending)
        self._send()

    def _send(self) -> None:
        self.gen += 1
        self.cluster.net.send(self.id, self.target, ClientRequest(self.id, self.seq, self.op))
        self.cluster.sim.after(self.retry, self._on_timeout, self.gen)

    def _on_timeout(self, gen: int) -> None:
        if gen != self.gen or self.pending is None:
            return
        if self.cluster.sim.now - self.pending.invoke > self.deadline:
            self.pending = None   # give up: the op stays open forever in the history
            self.cluster.sim.after(self.rng.uniform(*self.think), self._next)
            return
        self.target = self.rng.choice(self.servers)
        self._send()

    def receive(self, src: str, m: ClientReply) -> None:
        if self.pending is None or m.seq != self.seq:
            return   # a late or duplicated reply to an older request
        if m.ok:
            self.pending.response, self.pending.result = self.cluster.sim.now, m.result
            self.done.append(self.pending)
            self.cluster.on_client_done(self.pending)
            self.pending = None
            self.gen += 1
            self.cluster.sim.after(self.rng.uniform(*self.think), self._next)
            return
        if m.leader_hint is not None:
            self.target = m.leader_hint   # follow the redirect
        else:
            others = [s for s in self.servers if s != src] or self.servers
            self.target = self.rng.choice(others)
        self.gen += 1
        self.cluster.sim.after(5.0, self._resend, self.gen)

    def _resend(self, gen: int) -> None:
        if gen == self.gen and self.pending is not None:
            self._send()


# --------------------------------------------------------------------------- the cluster


class Cluster:
    """N Raft servers + clients on one simulated network, with fault-injection helpers."""

    def __init__(self, n=5, seed=0, cfg: Optional[RaftConfig] = None, n_clients=0,
                 client_kwargs=None, **net_kwargs):
        self.rng = random.Random(seed)
        self.cfg = cfg or RaftConfig()
        self.sim = Sim()
        self.net = Network(self.sim, random.Random(self.rng.random()), **net_kwargs)
        self.ids = [f"S{i + 1}" for i in range(n)]
        self.monitor = SafetyMonitor()
        self.nodes: Dict[str, RaftNode] = {}
        for nid in self.ids:
            node = RaftNode(nid, self.ids, self.sim, self.net, self.cfg,
                            random.Random(self.rng.random()), self.monitor)
            self.nodes[nid] = node
            self.net.register(nid, node)
        self.history: List[Op] = []
        self._values = 0
        self._recent: Dict[str, list] = {}
        self.clients = [Client(f"c{i + 1}", self, random.Random(self.rng.random()),
                               **(client_kwargs or {})) for i in range(n_clients)]
        self.crashes = self.partitions = 0

    def start(self, client_delay=300.0) -> "Cluster":
        for node in self.nodes.values():
            node.start()
        for c in self.clients:
            c.start(delay=client_delay)
        return self

    def unique_value(self) -> int:
        self._values += 1
        return self._values

    def recent_value(self, key: str, rng: random.Random):
        seen = self._recent.get(key)
        return rng.choice(seen[-3:]) if seen else None

    def on_client_done(self, op: Op) -> None:
        if op.kind in ("get", "put"):
            self._recent.setdefault(op.key, []).append(op.result if op.kind == "get" else op.a)

    # ---- faults

    def crash(self, nid: str) -> None:
        self.crashes += 1
        self.nodes[nid].crash()

    def restart(self, nid: str) -> None:
        self.nodes[nid].restart()

    def partition(self, *groups) -> None:
        self.partitions += 1
        self.net.partition(*groups)

    def heal(self) -> None:
        self.net.heal()

    # ---- observation

    def run(self, ms: float, stop=None) -> bool:
        return self.sim.run_until(self.sim.now + ms, stop)

    def leader(self) -> Optional[RaftNode]:
        live = [n for n in self.nodes.values() if n.state == LEADER and not n.crashed]
        return max(live, key=lambda n: n.current_term) if live else None

    def stable_leader(self) -> Optional[RaftNode]:
        """A live leader that has committed an entry of its own term (so it can serve)."""
        lead = self.leader()
        if lead is not None and lead.term_at(lead.commit_index) == lead.current_term:
            return lead
        return None

    def log_matching_violations(self) -> List[str]:
        """Log Matching: if two logs contain an entry with the same index and term, the logs
        are identical in all entries up through that index."""
        out = []
        nodes = list(self.nodes.values())
        for i, a in enumerate(nodes):
            for b in nodes[i + 1:]:
                lo = max(a.snap_index, b.snap_index) + 1
                hi = min(a.last_index(), b.last_index())
                last_same = 0
                for idx in range(hi, lo - 1, -1):
                    if a.term_at(idx) == b.term_at(idx):
                        last_same = idx
                        break
                for idx in range(lo, last_same + 1):
                    if a.entry(idx) != b.entry(idx):
                        out.append(f"Log Matching: {a.id}/{b.id} differ at {idx} "
                                   f"but agree at {last_same}")
                        break
        return out


# --------------------------------------------------------------------------- fuzzing


def fuzz_run(seed: int, n=5, cfg: Optional[RaftConfig] = None, fault_ms=2500.0,
             n_clients=3, heal_limit=3000.0) -> dict:
    """One randomized run: a fault phase (partitions, isolated leaders, crashes/restarts,
    message loss, duplicates, stragglers that reorder), then everything heals and we measure
    how long until a leader can commit again."""
    rng = random.Random(seed * 7919 + 1)
    drop = rng.choice([0.0, 0.02, 0.1])
    cl = Cluster(n=n, seed=seed, cfg=cfg, n_clients=n_clients,
                 client_kwargs={"stop_at": fault_ms}, delay=(1.0, 12.0), drop=drop,
                 duplicate=0.02, long_delay=0.03).start()
    t = 0.0
    while t < fault_ms:
        t += rng.uniform(60.0, 400.0)
        cl.sim.run_until(min(t, fault_ms))
        r = rng.random()
        down = [i for i in cl.ids if cl.nodes[i].crashed]
        if r < 0.25:
            ids = cl.ids[:]
            rng.shuffle(ids)
            k = rng.randint(1, n // 2)
            cl.partition(ids[:k], ids[k:])
        elif r < 0.35 and cl.leader() is not None:
            lead = cl.leader().id
            cl.partition([lead], [i for i in cl.ids if i != lead])
        elif r < 0.55:
            cl.heal()
        elif r < 0.75 and len(down) < n - 1:
            cl.crash(rng.choice([i for i in cl.ids if i not in down]))
        elif down:
            cl.restart(rng.choice(down))
    cl.sim.run_until(fault_ms)
    for i in cl.ids:   # heal: restart everyone, reconnect, stop losing messages
        if cl.nodes[i].crashed:
            cl.restart(i)
    cl.heal()
    cl.net.drop, cl.net.duplicate, cl.net.long_delay = 0.0, 0.0, 0.0
    t_heal = cl.sim.now
    elected = cl.run(heal_limit, stop=lambda: cl.stable_leader() is not None)
    t_live = cl.sim.now - t_heal if elected else None
    cl.run(1000.0)   # let every follower catch up, then compare state machines
    tops = max(nd.last_applied for nd in cl.nodes.values())
    states = [nd.kv.data for nd in cl.nodes.values() if nd.last_applied == tops]
    return {
        "cluster": cl,
        "violations": cl.monitor.violations + cl.log_matching_violations(),
        "liveness_ms": t_live,
        "converged": len(states) == n and all(s == states[0] for s in states),
        "terms": max(nd.current_term for nd in cl.nodes.values()),
        "leaders": len(cl.monitor.leaders),
        "committed": len(cl.monitor.committed),
        "history": cl.history,
        "crashes": cl.crashes,
        "partitions": cl.partitions,
        "net": dict(cl.net.stats),
        "snapshots": sum(nd.stats["snapshots_installed"] for nd in cl.nodes.values()),
    }


# --------------------------------------------------------------------------- scripted scenarios


class Probe:
    """A client endpoint for scripted scenarios: send a request, remember the replies."""

    def __init__(self, cluster: Cluster, name="probe"):
        self.cluster, self.id, self.crashed, self.replies, self.seq = cluster, name, False, [], 0
        cluster.net.register(name, self)

    def submit(self, nid: str, op: tuple) -> None:
        self.seq += 1
        self.cluster.net.send(self.id, nid, ClientRequest(self.id, self.seq, op))

    def receive(self, src: str, m: ClientReply) -> None:
        self.replies.append((src, m))


def scripted_cluster(n=5, **cfg_kwargs) -> Tuple[Cluster, Probe]:
    """No random elections (timeouts of ~11 days): the script decides who campaigns when."""
    cfg = RaftConfig(election_timeout=(1e9, 1e9), heartbeat=20.0, **cfg_kwargs)
    cl = Cluster(n=n, seed=0, cfg=cfg, delay=(1.0, 1.0)).start()
    return cl, Probe(cl)


def figure8_scenario(commit_only_current_term=True, trace=None) -> List[str]:
    """Figure 8 of the paper, step by step. Returns the safety violations observed.

    (a) S1 leads, replicates X at index 2 to S2 only.  (b) S1 crashes; S5 wins with votes from
    S3, S4 and appends Y at index 2 locally.  (c) S5 crashes; S1 restarts, wins a later term and
    copies X to a majority. Counting replicas would now 'commit' X ...  (d) ... but S1 crashes,
    S5 restarts and wins (its last term beats theirs) and overwrites X with Y everywhere."""
    cl, probe = scripted_cluster(noop_on_elect=False,
                                 commit_only_current_term=commit_only_current_term)
    if trace is not None:
        cl.net.trace = trace
    s = cl.nodes
    steps = [
        lambda: s["S1"].start_election(),
        lambda: probe.submit("S1", ("put", "k", "A", None)),
        lambda: cl.partition(["S1", "S2"], ["S3", "S4", "S5"]),
        lambda: probe.submit("S1", ("put", "k", "X", None)),
        lambda: (cl.crash("S1"), cl.heal()),
        lambda: s["S5"].start_election(),
        lambda: cl.partition(["S5"], ["S1", "S2", "S3", "S4"]),
        lambda: probe.submit("S5", ("put", "k", "Y", None)),
        lambda: (cl.crash("S5"), cl.restart("S1"), cl.heal()),
        lambda: s["S1"].start_election(),
        lambda: s["S1"].start_election() if s["S1"].state != LEADER else None,
        lambda: (cl.crash("S1"), cl.restart("S5")),
        lambda: s["S5"].start_election(),
        lambda: s["S5"].start_election() if s["S5"].state != LEADER else None,
        lambda: probe.submit("S5", ("put", "k", "Z", None)),
    ]
    for action in steps:
        action()
        cl.run(100.0)
    return cl.monitor.violations


def forgotten_vote_scenario(persist_vote=True) -> List[str]:
    """Why votedFor must be on stable storage: S3 votes for S1 in term 1, crashes, restarts,
    and is asked again by S2 in the same term. A server that forgot its vote votes twice."""
    cl, probe = scripted_cluster(n=3, persist_vote=persist_vote, noop_on_elect=False)
    cl.net.cut("S1", "S2")
    cl.net.cut("S2", "S3")
    s = cl.nodes
    for action in [lambda: s["S1"].start_election(),
                   lambda: (cl.crash("S3"), cl.restart("S3")),
                   lambda: (cl.net.cut_links.discard(("S2", "S3")),
                            cl.net.cut_links.discard(("S3", "S2")), s["S2"].start_election())]:
        action()
        cl.run(50.0)
    return cl.monitor.violations


def main():
    print("A 5-server Raft cluster, 3 clients, 2.5 s of partitions/crashes/loss, then heal.\n")
    for mode in ("log", "readindex", "lease"):
        res = fuzz_run(seed=7, cfg=RaftConfig(read_mode=mode, snapshot_every=20))
        ops = res["history"]
        done = sum(1 for o in ops if o.response is not None)
        print(f"read_mode={mode:9s}  terms={res['terms']:3d}  leaders={res['leaders']:3d}  "
              f"committed={res['committed']:4d}  ops answered={done}/{len(ops)}  "
              f"crashes={res['crashes']}  partitions={res['partitions']}  "
              f"snapshots installed={res['snapshots']}")
        print(f"   messages: {res['net']}")
        live = res["liveness_ms"]
        print(f"   leader + commit {live:.0f} ms after heal; replicas converged: "
              f"{res['converged']}; safety violations: {len(res['violations'])}")


if __name__ == "__main__":
    main()
