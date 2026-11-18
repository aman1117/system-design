"""
A step-by-step terminal walkthrough of a Kafka-like system, using the real code of this folder:
producers append keyed records to partitions (murmur2), a consumer group reads them and commits
offsets, a consumer dies mid-batch, the group rebalances and the new owner re-reads everything
after the last commit (at-least-once in action), a consumer joins (sticky assignment), and then
one partition's replicas: LEO, high watermark and ISR as records are produced, a leader crash
that loses an acks=1 write, and acks=all + min.insync.replicas that refuses to lose it.

Run:
    python messaging/kafka_visual.py              press Enter between steps
    python messaging/kafka_visual.py --no-pause   print everything at once
"""
from __future__ import annotations

import sys
from typing import Dict, List

from consumer_group import GroupCoordinator
from log_broker import PartitionLog, ReplicatedPartition, partition_for

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def step(title: str) -> None:
    print("\n" + "=" * 92)
    print(" " + title)
    print("=" * 92)


def draw_logs(logs: List[PartitionLog], marks: Dict[int, Dict[str, int]]) -> None:
    """One row per partition; '^name' under the cell at that offset (next record to read)."""
    for p, log in enumerate(logs):
        cells = [f"{r.offset}:{r.key[-2:]}" for r in log.records()]
        print(f"  P{p} │" + "│".join(f"{c:^6s}" for c in cells) + "│")
        for name, off in sorted(marks.get(p, {}).items(), key=lambda kv: kv[1]):
            print("      " + " " * (7 * off) + f"^ {name} = {off}")


def main() -> None:
    step("1. Producers append keyed records; partition = murmur2(key) % 3")
    logs = [PartitionLog() for _ in range(3)]
    keys = ["user-11", "user-12", "user-13", "user-11", "user-14", "user-12", "user-15",
            "user-11", "user-16", "user-13", "user-17", "user-12"]
    for k in keys:
        p = partition_for(k, 3)
        off = logs[p].append(k, f"{k} paid")
        print(f"  send(key={k}) -> P{p} offset {off}")
    print("\n  Every record of user-11 is in the same partition, in send order: per-key order.")
    draw_logs(logs, {})
    pause()

    step("2. Consumer group 'billing' with c1, c2 (sticky assignor)")
    tps = [("payments", p) for p in range(3)]
    coord = GroupCoordinator(tps, assignor="sticky", session_timeout=10.0)
    coord.join("c1", 0.0)
    coord.join("c2", 0.0)
    owners = {tp[1]: m for m, parts in coord.assignment.items() for tp in parts}
    print(f"  generation {coord.generation}: " +
          ", ".join(f"P{p}->{m}" for p, m in sorted(owners.items())))
    position = {p: 0 for p in range(3)}
    processed: List[str] = []
    for p in range(3):
        for rec in logs[p].read(0, 3):
            processed.append(f"P{p}:{rec.offset}")
            position[p] = rec.offset + 1
        if owners[p] == "c1":                     # c1 commits after its batch; c2 not yet
            coord.commit("c1", coord.generation, ("payments", p), position[p])
    print("  each consumer processed up to 3 records per partition; c1 committed, c2 has not:")
    for p in range(3):
        print(f"    P{p} ({owners[p]}): processed offsets 0..{position[p] - 1}, committed "
              f"offset {coord.committed.get(('payments', p), 0)} (= next record to read)")
    draw_logs(logs, {p: {"committed": coord.committed.get(("payments", p), 0)}
                     for p in range(3)})
    pause()

    step("3. c2 stops heartbeating (crash / long GC pause); after session.timeout the group "
         "rebalances")
    for t in (3.0, 6.0, 9.0, 12.0):
        coord.heartbeat("c1", t)
        dead = coord.expire(t)
        print(f"  t={t:4.1f}s  heartbeat c1" + (f"   -> {dead} expired, rebalance" if dead else ""))
    owners = {tp[1]: m for m, parts in coord.assignment.items() for tp in parts}
    print(f"  generation {coord.generation}: " +
          ", ".join(f"P{p}->{m}" for p, m in sorted(owners.items())))
    print(f"  a late commit from c2 with generation {coord.generation - 1}: accepted = "
          f"{coord.commit('c2', coord.generation - 1, ('payments', 0), 99)} (ILLEGAL_GENERATION)")
    redo = []
    for p in range(3):
        start = coord.committed.get(("payments", p), 0)
        for rec in logs[p].read(start, 3):
            tag = f"P{p}:{rec.offset}"
            if tag in processed:
                redo.append(tag)
    print(f"  c1 resumes every partition from its committed offset and re-processes {redo}:")
    print("  those records were processed but not committed before the crash. At-least-once.")
    pause()

    step("4. c3 joins: the sticky assignor moves as few partitions as possible")
    before = dict(coord.assignment)
    coord.join("c3", 13.0)
    owners_after = {tp[1]: m for m, parts in coord.assignment.items() for tp in parts}
    owners_before = {tp[1]: m for m, parts in before.items() for tp in parts}
    for p in range(3):
        moved = " (moved)" if owners_before[p] != owners_after[p] else ""
        print(f"  P{p}: {owners_before[p]} -> {owners_after[p]}{moved}")
    print(f"  generation {coord.generation}; only moved partitions pause and reload state.")
    pause()

    step("5. Replication of one partition: leader B0, followers B1, B2 (acks=1)")
    part = ReplicatedPartition(3, min_isr=2, lag_max_ms=5.0)

    def show(note: str = "") -> None:
        for rep in part.replicas:
            role = "follower" if rep.alive else "DEAD    "
            role = "leader  " if rep.rid == part.leader else role
            vals = " ".join(r.value for r in rep.log.records())
            print(f"  B{rep.rid} {role} LEO={rep.log.log_end_offset}  [{vals}]")
        print(f"  ISR={sorted(part.isr)}  HW={part.hw}  epoch={part.epoch}  {note}")

    for i, v in enumerate(["a", "b", "c"]):
        part.tick(float(i))
        part.produce(v, "1")
        part.fetch(1)
        part.fetch(2)
    show("(all replicated: HW = 3)")
    pause()
    part.tick(3.0)
    print("\n  produce 'd' with acks=1: the leader appends and acks immediately")
    print("  status:", part.produce("d", "1")[0])
    show("(followers have not fetched 'd' yet; HW stays 3, consumers cannot see 'd')")
    pause()
    print("\n  B0 crashes before any follower fetches 'd'. The controller elects B1 (in the ISR).")
    part.crash(0)
    part.restart(0)
    show("(B0 came back as a follower and truncated 'd' to match the new leader's epoch)")
    print("  'd' was ACKNOWLEDGED to the producer and is gone: acks=1 trades durability "
          "for latency.")
    pause()

    step("6. The same with acks=all and min.insync.replicas=2")
    part = ReplicatedPartition(3, min_isr=2, lag_max_ms=5.0)
    for i, v in enumerate(["a", "b", "c"]):
        part.tick(float(i))
        part.produce(v, "all")
        part.fetch(1)
        part.fetch(2)
    part.drain_acks()
    part.tick(3.0)
    print("  produce 'd' with acks=all:", part.produce("d", "all")[0],
          "(waiting for every ISR member)")
    part.fetch(1)
    print("  B1 fetched 'd'; acked so far:", part.drain_acks(), f"HW={part.hw}")
    part.tick(10.0)
    part.fetch(1)
    print("  B2 is slow; after replica.lag.time.max.ms it leaves the ISR -> "
          f"ISR={sorted(part.isr)}")
    print("  acked now:", part.drain_acks(), f"HW={part.hw}  (ISR is B0, B1: both have 'd')")
    part.crash(0)
    show("<- B0 crashed; B1 leads and has 'd'")
    part.crash(2)
    print("  B2 also dies: ISR =", sorted(part.isr), "< min.insync.replicas=2")
    print("  produce 'e' with acks=all ->", part.produce("e", "all")[0],
          "(refused: better an error than a write that lives on one disk)")
    print("\nDone. Re-run with --no-pause to print everything at once.")


if __name__ == "__main__":
    main()
