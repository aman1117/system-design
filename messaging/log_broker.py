"""
A Kafka-like log broker, built from scratch: one partition is an append-only log split into
segments; retention deletes whole old segments; compaction keeps the latest record per key; a
producer maps keys to partitions with Kafka's own murmur2 hash; an idempotent producer's
(producer id, sequence number) lets the broker drop retried duplicates; and a replicated
partition has a leader, followers, an in-sync replica set (ISR), a high watermark and leader
epochs, so you can watch acks=1 lose acknowledged writes and acks=all + min.insync.replicas not.

The key idea: a log is the simplest storage structure there is (append at the end, read from an
offset), and almost every guarantee Kafka gives is a statement about *which prefix* of that log
is safe: the high watermark is the prefix every in-sync replica has, so a consumer only reads
below it and a newly elected leader always has it.

Run:
    python messaging/log_broker.py
"""
from __future__ import annotations

import bisect
import random
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Set, Tuple


# --------------------------------------------------------------------------------------------
# Partitioning: Kafka's default partitioner for keyed records
# --------------------------------------------------------------------------------------------

def murmur2(data: bytes) -> int:
    """Kafka's murmur2 (org.apache.kafka.common.utils.Utils.murmur2), as a signed 32-bit int."""
    m, r = 0x5BD1E995, 24
    length = len(data)
    h = (0x9747B28C ^ length) & 0xFFFFFFFF
    for i in range(length // 4):
        j = 4 * i
        k = data[j] | (data[j + 1] << 8) | (data[j + 2] << 16) | (data[j + 3] << 24)
        k = (k * m) & 0xFFFFFFFF
        k ^= k >> r
        k = (k * m) & 0xFFFFFFFF
        h = ((h * m) & 0xFFFFFFFF) ^ k
    tail, rem = length & ~3, length % 4
    if rem == 3:
        h ^= data[tail + 2] << 16
    if rem >= 2:
        h ^= data[tail + 1] << 8
    if rem >= 1:
        h ^= data[tail]
        h = (h * m) & 0xFFFFFFFF
    h ^= h >> 13
    h = (h * m) & 0xFFFFFFFF
    h ^= h >> 15
    return h - (1 << 32) if h & 0x80000000 else h


def partition_for(key: str, n_partitions: int) -> int:
    """Same key -> same partition -> per-key order. toPositive(murmur2(key)) % n."""
    return (murmur2(key.encode("utf-8")) & 0x7FFFFFFF) % n_partitions


# --------------------------------------------------------------------------------------------
# One partition: an append-only log of segments
# --------------------------------------------------------------------------------------------

@dataclass
class Record:
    offset: int
    key: Optional[str]
    value: Optional[str]          # None = tombstone (delete marker for compacted topics)
    timestamp: float
    epoch: int = 0                # leader epoch of the leader that appended it
    pid: int = -1                 # idempotent producer id (-1 = none)
    seq: int = -1                 # per-(pid, partition) sequence number

    def size(self) -> int:
        """Rough on-disk size: 20 B of framing + key + value."""
        return 20 + len(self.key or "") + len(self.value or "")


@dataclass
class Segment:
    base_offset: int
    records: List[Record] = field(default_factory=list)
    size: int = 0
    offsets: List[int] = field(default_factory=list)    # the offset index: bisect into it

    def set_records(self, records: List[Record]) -> None:
        self.records = records
        self.offsets = [r.offset for r in records]
        self.size = sum(r.size() for r in records)

    def max_timestamp(self) -> float:
        return max((r.timestamp for r in self.records), default=float("-inf"))


class OffsetOutOfRange(Exception):
    pass


class OutOfOrderSequence(Exception):
    pass


class PartitionLog:
    """Append-only log. Offsets are assigned by the log and never reused, even after retention
    or compaction remove records (consumers just see gaps)."""

    def __init__(self, segment_bytes: int = 1024, retention_ms: Optional[float] = None,
                 retention_bytes: Optional[int] = None, segment_ms: Optional[float] = None):
        self.segment_bytes = segment_bytes
        self.segment_ms = segment_ms
        self.retention_ms = retention_ms
        self.retention_bytes = retention_bytes
        self.segments: List[Segment] = [Segment(0)]
        self.next_offset = 0
        self.producers: Dict[int, Tuple[int, int]] = {}   # pid -> (last seq, its offset)

    # --- offsets
    @property
    def log_start_offset(self) -> int:
        for seg in self.segments:
            if seg.records:
                return seg.records[0].offset
        return self.next_offset

    @property
    def log_end_offset(self) -> int:
        """LEO: the offset the *next* record will get."""
        return self.next_offset

    def size(self) -> int:
        return sum(s.size for s in self.segments)

    def records(self) -> List[Record]:
        return [r for s in self.segments for r in s.records]

    # --- write path
    def append(self, key: Optional[str], value: Optional[str], timestamp: float = 0.0,
               epoch: int = 0, pid: int = -1, seq: int = -1) -> int:
        if pid >= 0:
            last_seq, last_offset = self.producers.get(pid, (-1, -1))
            if seq <= last_seq:
                return last_offset if seq == last_seq else -1   # duplicate: already in the log
            if seq != last_seq + 1:
                raise OutOfOrderSequence(f"pid {pid}: expected seq {last_seq + 1}, got {seq}")
        rec = Record(self.next_offset, key, value, timestamp, epoch, pid, seq)
        active = self.segments[-1]
        too_long = (self.segment_ms is not None and active.records
                    and rec.timestamp - active.records[0].timestamp > self.segment_ms)
        if active.records and (active.size + rec.size() > self.segment_bytes or too_long):
            active = Segment(self.next_offset)              # roll (segment.bytes / segment.ms)
            self.segments.append(active)
        active.records.append(rec)
        active.offsets.append(rec.offset)
        active.size += rec.size()
        self.next_offset += 1
        if pid >= 0:
            self.producers[pid] = (seq, rec.offset)
        return rec.offset

    def append_record(self, rec: Record) -> None:
        """Follower path: copy a leader's record verbatim (same offset, same epoch)."""
        assert rec.offset == self.next_offset, (rec.offset, self.next_offset)
        self.append(rec.key, rec.value, rec.timestamp, rec.epoch)

    # --- read path
    def read(self, offset: int, max_records: int = 100,
             upto: Optional[int] = None) -> List[Record]:
        """Records with offset >= `offset`, below `upto` (the high watermark, for consumers)."""
        if offset < self.log_start_offset or offset > self.log_end_offset:
            raise OffsetOutOfRange(f"{offset} not in [{self.log_start_offset}, "
                                   f"{self.log_end_offset}]")
        limit = self.log_end_offset if upto is None else upto
        out: List[Record] = []
        for seg in self.segments:
            if not seg.records or seg.offsets[-1] < offset:
                continue
            for r in seg.records[bisect.bisect_left(seg.offsets, offset):]:
                if r.offset >= limit or len(out) >= max_records:
                    return out
                out.append(r)
        return out

    # --- cleanup: retention and compaction
    def enforce_retention(self, now: float) -> int:
        """Delete whole segments, oldest first, whose newest record is older than retention_ms,
        or while the rest of the log still holds retention_bytes. Like Kafka's UnifiedLog, an
        expired *active* segment is deleted too: an empty active segment is rolled at the log
        end offset first, so offsets are never reused (Kafka also waits for the high watermark
        to cover it; this single-replica log has none). Size retention never deletes the active
        segment. Returns the number of segments deleted."""
        deleted = 0
        while self.segments[0].records:
            oldest = self.segments[0]
            too_old = (self.retention_ms is not None
                       and oldest.max_timestamp() < now - self.retention_ms)
            too_big = (len(self.segments) > 1 and self.retention_bytes is not None
                       and self.size() - oldest.size >= self.retention_bytes)
            if not (too_old or too_big):
                break
            if len(self.segments) == 1:
                self.segments.append(Segment(self.next_offset))   # roll, then delete the old one
            self.segments.pop(0)
            deleted += 1
        return deleted

    def compact(self, now: float = 0.0, delete_retention_ms: float = float("inf")) -> int:
        """Log compaction: in the closed segments, keep only the latest record per key.
        Tombstones survive `delete_retention_ms` (delete.retention.ms) so consumers can see the
        delete. Like Kafka's cleaner, the active segment is never touched. Returns records
        removed."""
        closed = self.segments[:-1]
        latest: Dict[Optional[str], int] = {}
        for seg in closed:
            for r in seg.records:
                latest[r.key] = r.offset
        removed = 0
        for seg in closed:
            keep = []
            for r in seg.records:
                superseded = latest[r.key] != r.offset
                expired_tombstone = r.value is None and r.timestamp < now - delete_retention_ms
                if superseded or expired_tombstone:
                    removed += 1
                else:
                    keep.append(r)
            seg.set_records(keep)
        self.segments = [s for s in closed if s.records] + [self.segments[-1]]
        return removed

    def truncate_to(self, offset: int) -> int:
        """Drop every record at or after `offset` (a follower discarding a divergent suffix)."""
        dropped = 0
        for seg in self.segments:
            before = len(seg.records)
            seg.set_records(seg.records[:bisect.bisect_left(seg.offsets, offset)])
            dropped += before - len(seg.records)
        self.next_offset = min(self.next_offset, offset)
        self.segments = [s for s in self.segments if s.records] or [Segment(self.next_offset)]
        return dropped

    # --- leader epochs (the KIP-101 / KIP-279 truncation protocol)
    def epoch_starts(self) -> List[Tuple[int, int]]:
        """[(epoch, first offset of that epoch)]: the 'leader epoch cache'."""
        out: List[Tuple[int, int]] = []
        for r in self.records():
            if not out or out[-1][0] != r.epoch:
                out.append((r.epoch, r.offset))
        return out

    def end_offset_for_epoch(self, epoch: int) -> Tuple[int, int]:
        """OffsetsForLeaderEpoch: (largest epoch <= `epoch` in this log, the offset where that
        epoch ends = start of the next epoch, or the LEO)."""
        starts = self.epoch_starts()
        best = -1
        for i, (e, _) in enumerate(starts):
            if e <= epoch:
                best = i
        if best < 0:
            return -1, self.log_start_offset
        end = starts[best + 1][1] if best + 1 < len(starts) else self.log_end_offset
        return starts[best][0], end


def record_lifetime(write_every: Optional[int], retention: float = 168.0,
                    segment_ms: float = 168.0, closed_only: bool = False,
                    horizon: int = 5000) -> Optional[int]:
    """Hours until record 0 (written at t=0) is deleted, with retention checked every hour.
    `write_every` = hours between later writes (None = the partition goes idle after t=0).
    `closed_only=True` is the broken rule "retention never deletes the active segment" (a
    negative control). Returns None if the record outlives `horizon` hours."""
    log = PartitionLog(segment_bytes=1 << 30, retention_ms=retention, segment_ms=segment_ms)
    for t in range(horizon):
        if t == 0 or (write_every and t % write_every == 0):
            log.append("k", "v", timestamp=float(t))
        if closed_only:
            while (len(log.segments) > 1
                   and log.segments[0].max_timestamp() < t - retention):
                log.segments.pop(0)
        else:
            log.enforce_retention(now=float(t))
        if log.log_start_offset > 0:
            return t
    return None


def divergence_offset(follower: PartitionLog, leader: PartitionLog) -> int:
    """Where a follower must truncate before fetching from a (new) leader, computed the way
    Kafka does it: ask the leader where the follower's last epoch ends, without scanning."""
    starts = follower.epoch_starts()
    if not starts:
        return follower.log_end_offset
    leader_epoch, leader_end = leader.end_offset_for_epoch(starts[-1][0])
    if leader_epoch < 0:
        return follower.log_start_offset
    _, follower_end = follower.end_offset_for_epoch(leader_epoch)
    return min(leader_end, follower_end, follower.log_end_offset)


def divergence_offset_bruteforce(follower: PartitionLog, leader: PartitionLog) -> int:
    """Reference: the first offset where (offset, epoch) differ."""
    lrec = {r.offset: r.epoch for r in leader.records()}
    for r in follower.records():
        if lrec.get(r.offset) != r.epoch:
            return r.offset
    return follower.log_end_offset


# --------------------------------------------------------------------------------------------
# Producer: keys -> partitions, and the idempotent producer under retries
# --------------------------------------------------------------------------------------------

class Producer:
    """Keyed records go to partition_for(key); keyless records round-robin. With
    `idempotent=True` every record carries (pid, seq) so broker-side retries are harmless."""

    _next_pid = 1000

    def __init__(self, partitions: List[PartitionLog], idempotent: bool = False):
        self.partitions = partitions
        self.idempotent = idempotent
        self.pid = Producer._next_pid if idempotent else -1
        Producer._next_pid += 1
        self.seq = [0] * len(partitions)
        self._rr = 0

    def choose(self, key: Optional[str]) -> int:
        if key is not None:
            return partition_for(key, len(self.partitions))
        self._rr = (self._rr + 1) % len(self.partitions)
        return self._rr

    def send(self, key: Optional[str], value: str, timestamp: float = 0.0) -> Tuple[int, int]:
        p = self.choose(key)
        seq = self.seq[p] if self.idempotent else -1
        offset = self.partitions[p].append(key, value, timestamp, pid=self.pid, seq=seq)
        if self.idempotent:
            self.seq[p] += 1
        return p, offset


def simulate_retries(idempotent: bool, n: int = 300, max_in_flight: int = 5,
                     p_drop_request: float = 0.05, p_drop_response: float = 0.05,
                     seed: int = 0) -> List[str]:
    """One producer, one partition, an unreliable network. Up to `max_in_flight` requests are
    outstanding; a request can be lost on the way (the broker never sees it) or its response
    can be lost (the broker appended it, the producer times out). Unacked requests are retried
    in order.

    Returns the values in the log. Without idempotence you get duplicates (lost responses) and
    reordering (a lost request overtaken by the next one). With it, the log is exactly 0..n-1:
    the broker drops seq <= last seq as a duplicate and rejects a gap with OutOfOrderSequence."""
    rng = random.Random(seed)
    log = PartitionLog(segment_bytes=1 << 20)
    pid = 1 if idempotent else -1
    pending = list(range(n))                 # sequence numbers not yet acknowledged, in order
    while pending:
        acked = set()
        for seq in pending[:max_in_flight]:
            if rng.random() < p_drop_request:
                continue                         # lost on the way: the broker never sees it
            try:
                log.append(None, f"m{seq}", pid=pid, seq=seq if idempotent else -1)
            except OutOfOrderSequence:
                continue                         # an earlier seq is missing: retry later
            if rng.random() >= p_drop_response:
                acked.add(seq)
        pending = [s for s in pending if s not in acked]
    return [r.value for r in log.records()]


# --------------------------------------------------------------------------------------------
# Replication: leader, followers, ISR, high watermark, acks, leader election
# --------------------------------------------------------------------------------------------

@dataclass
class Replica:
    rid: int
    log: PartitionLog
    alive: bool = True
    last_caught_up: float = 0.0
    hw: int = 0


class ReplicatedPartition:
    """One partition replicated on `n` brokers. Followers pull (fetch) from the leader; the
    leader tracks each follower's log end offset (LEO). The ISR is the set of replicas that
    have fully caught up within the last `lag_max_ms` (replica.lag.time.max.ms). The high
    watermark (HW) is the minimum LEO over the ISR: everything below it is on every in-sync
    replica, so it is 'committed' and is all a consumer may read.

    acks=0    the producer does not wait at all
    acks=1    ack when the leader has appended
    acks=all  ack when the HW passes the record (every ISR member has it); refused up front
              with NOT_ENOUGH_REPLICAS if |ISR| < min_isr (min.insync.replicas)
    """

    def __init__(self, n: int = 3, min_isr: int = 2, lag_max_ms: float = 30.0,
                 unclean: bool = False):
        self.replicas = [Replica(i, PartitionLog(segment_bytes=1 << 20)) for i in range(n)]
        self.leader: Optional[int] = 0
        self.epoch = 0
        self.isr: Set[int] = set(range(n))
        self.follower_leo: Dict[int, int] = {i: 0 for i in range(n)}
        self.min_isr, self.lag_max_ms, self.unclean = min_isr, lag_max_ms, unclean
        self.pending: List[Tuple[int, str]] = []      # (offset, value) waiting for acks=all
        self.now = 0.0
        self.offline_ms = 0.0
        self.elections = 0
        self.audit: Optional[List[Tuple[int, int]]] = None   # (epoch-based, brute force) pairs

    @property
    def hw(self) -> int:
        return self.replicas[self.leader].hw if self.leader is not None else 0

    def leader_log(self) -> PartitionLog:
        return self.replicas[self.leader].log

    # --- produce
    def produce(self, value: str, acks: str) -> Tuple[str, Optional[int]]:
        """Returns (status, offset): 'acked', 'pending' (acks=all: wait for the HW),
        'unavailable' (no leader) or 'not_enough_replicas'."""
        if self.leader is None:
            return ("acked" if acks == "0" else "unavailable"), None
        if acks == "all" and len(self.isr) < self.min_isr:
            return "not_enough_replicas", None
        off = self.leader_log().append(None, value, self.now, epoch=self.epoch)
        self.follower_leo[self.leader] = self.leader_log().log_end_offset
        self._advance_hw()
        if acks in ("0", "1"):
            return "acked", off
        self.pending.append((off, value))
        return "pending", off

    def drain_acks(self) -> List[str]:
        """acks=all requests whose record is now below the HW."""
        done = [v for off, v in self.pending if off < self.hw]
        self.pending = [(off, v) for off, v in self.pending if off >= self.hw]
        return done

    # --- replication
    def fetch(self, rid: int, max_records: int = 5) -> None:
        """Follower `rid` pulls from the leader starting at its own LEO."""
        rep = self.replicas[rid]
        if self.leader is None or rid == self.leader or not rep.alive:
            return
        leader = self.replicas[self.leader]
        for rec in leader.log.read(rep.log.log_end_offset, max_records):
            rep.log.append_record(rec)
        self.follower_leo[rid] = rep.log.log_end_offset
        if rep.log.log_end_offset == leader.log.log_end_offset:
            rep.last_caught_up = self.now
        if rid not in self.isr and rep.log.log_end_offset >= leader.hw:
            self.isr.add(rid)                                   # ISR expand
            rep.last_caught_up = self.now
        self._advance_hw()
        rep.hw = min(leader.hw, rep.log.log_end_offset)

    def tick(self, now: float) -> None:
        """Advance time; shrink the ISR of followers that have not caught up recently."""
        if self.leader is None:
            self.offline_ms += now - self.now
        self.now = now
        if self.leader is None:
            return
        for rid in list(self.isr):
            if rid != self.leader and now - self.replicas[rid].last_caught_up > self.lag_max_ms:
                self.isr.discard(rid)                           # ISR shrink
        self._advance_hw()

    def _advance_hw(self) -> None:
        leader = self.replicas[self.leader]
        leader.hw = max(leader.hw, min(self.follower_leo[r] for r in self.isr))

    # --- failures and leader election
    def crash(self, rid: int, lose_disk: bool = False) -> None:
        """A broker dies. The controller removes it from the ISR unless it is the last member
        (then the ISR stays {rid} and the partition waits for it: clean election)."""
        rep = self.replicas[rid]
        rep.alive = False
        if lose_disk:
            rep.log = PartitionLog(segment_bytes=1 << 20)
            rep.hw = 0
        if len(self.isr) > 1:
            self.isr.discard(rid)
        if rid == self.leader:
            self.pending = []          # in-flight acks=all requests fail; the producer retries
            self._elect()

    def _elect(self) -> None:
        """The controller picks a live ISR member (clean election). Only if unclean leader
        election is enabled may it pick an out-of-sync live replica, which can lack records
        that were already acknowledged."""
        live_isr = sorted(r for r in self.isr if self.replicas[r].alive)
        live_any = sorted(r.rid for r in self.replicas if r.alive)
        if live_isr:
            new = live_isr[0]
        elif self.unclean and live_any:
            new = live_any[0]
            self.isr = {new}
        else:
            self.leader = None                                  # offline until an ISR member
            return                                              # comes back
        self.leader, self.epoch = new, self.epoch + 1
        self.elections += 1
        self.isr = {r for r in self.isr if self.replicas[r].alive} | {new}
        for r in self.isr:
            self.replicas[r].last_caught_up = self.now
        leader_log = self.leader_log()
        for rep in self.replicas:
            if rep.rid != new and rep.alive:
                self._truncate(rep)
            self.follower_leo[rep.rid] = rep.log.log_end_offset
        rep = self.replicas[new]
        rep.hw = min(max(rep.hw, min(self.follower_leo[r] for r in self.isr)),
                     leader_log.log_end_offset)

    def restart(self, rid: int) -> None:
        rep = self.replicas[rid]
        rep.alive = True
        rep.last_caught_up = float("-inf")
        if self.leader is None:
            if rid in self.isr or self.unclean:
                self._elect()
            return
        self._truncate(rep)
        self.follower_leo[rid] = rep.log.log_end_offset

    def _truncate(self, rep: Replica) -> None:
        cut = divergence_offset(rep.log, self.leader_log())
        if self.audit is not None:
            self.audit.append((cut, divergence_offset_bruteforce(rep.log, self.leader_log())))
        rep.log.truncate_to(cut)

    def committed_values(self) -> List[str]:
        log = self.leader_log()
        return [r.value for r in log.read(log.log_start_offset, 10 ** 9, upto=self.hw)]


def simulate_failures(acks: str, min_isr: int = 2, unclean: bool = False, n_steps: int = 600,
                      p_fetch: float = 0.6, p_crash: float = 0.01, seed: int = 0,
                      lag_max_ms: float = 10.0, observe=None) -> Dict[str, int]:
    """Random interleaving of produce / follower fetch / broker crash / restart on a 3-replica
    partition, 1 ms per step, one produce per step. At the end every broker restarts and
    catches up, and we count acknowledged values missing from the final log: data the
    producer was told was safe, but isn't. `observe(part)` is called after every step."""
    rng = random.Random(seed)
    part = ReplicatedPartition(3, min_isr=min_isr, lag_max_ms=lag_max_ms, unclean=unclean)
    if observe is not None:
        part.audit = []
    acked: List[str] = []
    errors = 0
    down: Dict[int, int] = {}
    for step in range(n_steps):
        part.tick(float(step))
        status, _ = part.produce(f"v{step}", acks)
        if status == "acked":
            acked.append(f"v{step}")
        elif status in ("unavailable", "not_enough_replicas"):
            errors += 1
        for rep in part.replicas:
            if rng.random() < p_fetch:
                part.fetch(rep.rid)
        acked.extend(part.drain_acks())
        for rid, back_at in sorted(down.items()):
            if step >= back_at:
                part.restart(rid)
                del down[rid]
        if rng.random() < p_crash and len(down) < 2:
            alive = [r.rid for r in part.replicas if r.alive]
            if part.leader is not None and rng.random() < 0.7:
                victim = part.leader
            else:
                victim = rng.choice(alive)
            part.crash(victim)
            down[victim] = step + rng.randint(5, 60)
        if observe is not None:
            observe(part)
    for rid in sorted(down):
        part.restart(rid)
    for t in range(200):
        part.tick(float(n_steps + t))
        for rep in part.replicas:
            part.fetch(rep.rid, 1000)
    final = set(r.value for r in part.leader_log().records())
    lost = sum(1 for v in acked if v not in final)
    return {"acked": len(acked), "lost": lost, "errors": errors,
            "offline_ms": int(part.offline_ms), "elections": part.elections}


LOSS_CONFIGS = [("0", 1, False), ("1", 1, False), ("all", 1, False), ("all", 2, False),
                ("all", 1, True), ("all", 2, True)]


def loss_table(trials: int = 200) -> List[Dict[str, object]]:
    rows = []
    for acks, min_isr, unclean in LOSS_CONFIGS:
        tot = {"acked": 0, "lost": 0, "errors": 0, "offline_ms": 0, "elections": 0}
        for seed in range(trials):
            for k, v in simulate_failures(acks, min_isr, unclean, seed=seed).items():
                tot[k] += v
        rows.append(dict(acks=acks, min_isr=min_isr, unclean=unclean, **tot))
    return rows


def main() -> None:
    print("Kafka's default partitioner: partition = toPositive(murmur2(key)) % n")
    for key in ("user-42", "user-43", "order-7"):
        print(f"  {key:8s} murmur2 = {murmur2(key.encode()):12d} -> partition "
              f"{partition_for(key, 6)} of 6")

    log = PartitionLog(segment_bytes=90, retention_ms=50)
    for i in range(12):
        log.append(f"k{i % 3}", f"v{i}", timestamp=float(i * 10))
    print(f"\nA log of 12 records: {len(log.segments)} segments, offsets "
          f"[{log.log_start_offset}, {log.log_end_offset}), {log.size()} bytes")
    removed = log.compact()
    print(f"  compaction removed {removed} superseded records; now "
          f"{[(r.offset, r.key, r.value) for r in log.records()]}")
    deleted = log.enforce_retention(now=200.0)
    print(f"  retention at t=200 ms (retention.ms=50): {deleted} segment(s) deleted, "
          f"log start offset {log.log_start_offset}")
    idle, trickle = record_lifetime(None), record_lifetime(1)
    print(f"  retention.ms = segment.ms = 7 d: the first record lives {idle / 24:.1f} d if the "
          f"partition then goes idle, {trickle / 24:.1f} d under one write per hour")

    print("\nRetries over a lossy network (300 messages, 5 in flight, 5% request/response loss):")
    for idem in (False, True):
        vals = simulate_retries(idem, seed=1)
        nums = [int(v[1:]) for v in vals]
        inversions = sum(1 for a, b in zip(nums, nums[1:]) if b < a)
        print(f"  idempotent={idem!s:5s}: {len(vals)} records in the log, "
              f"{len(vals) - len(set(vals))} duplicates, {inversions} order inversions")

    print("\nAcked-but-lost writes over 100 random failure runs (3 replicas, 600 ms each):")
    for row in loss_table(100):
        print(f"  acks={row['acks']:3s} min.insync={row['min_isr']} "
              f"unclean={row['unclean']!s:5s}: {row['lost']:5d} lost of {row['acked']:6d} "
              f"acked, {row['errors']:6d} produce errors, offline {row['offline_ms']:6d} ms")


if __name__ == "__main__":
    main()
