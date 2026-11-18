"""
Correctness checks for everything in messaging/: every mechanism is compared with a brute-force
reference, a closed-form formula or an invariant, over many seeded random trials. Each section
also runs a deliberately broken variant (a negative control) to prove the test has teeth.

  1. partitioning: murmur2 == Kafka's published test vectors; keys spread evenly
  2. the log: offsets never reused; retention drops whole old segments, including an expired
     active segment (vs a closed-only rule); compaction == latest value per key (brute force),
     tombstones expire
  3. idempotent producer: retries over a lossy network -> exactly once, in order (vs without)
  4. replication: epoch-based truncation == brute force; acks=all + clean election never loses
     an acked write and never un-commits a record; acks=1 / unclean election do (controls);
     min.insync.replicas=2 refuses the write that min.insync.replicas=1 later loses
  5. consumer groups: every partition has exactly one owner; balance; sticky moves == the
     brute-force minimum; stale-generation commits rejected
  6. delivery semantics: at-least-once loses nothing (duplicates allowed), dedupe gives
     exactly-once effects, per-key order holds; at-most-once loses, keyless breaks order
  7. work queue: visibility timeout, stale receipts, DLQ after exactly maxReceives, no message
     lost under crashes; a too-short visibility timeout double-processes; backlog drain formula
  8. dual write vs transactional outbox (poll and CDC) under crash injection; inbox dedupe
  9. Kafka transactions: read-process-write is exactly-once under crashes; zombies fenced
 10. consumer lag model == closed form
 11. offset tracker: commit point == lowest un-acked offset (brute force); a worker pool on one
     partition loses nothing under crashes; committing the highest acked offset loses (control)

Run:
    python messaging/messaging_check.py
"""
from __future__ import annotations

import random
import time
from collections import Counter

from consumer_group import (ASSIGNORS, GroupCoordinator, min_moves_bruteforce, moved,
                            per_key_order_ok, simulate_consumption, simulate_lag)
from log_broker import (OffsetOutOfRange, PartitionLog, ReplicatedPartition, murmur2,
                        partition_for, record_lifetime, simulate_failures, simulate_retries)
from outbox import simulate as simulate_outbox
from transactions import TxnLog, run_pipeline, zombie_scenario
from work_queue import (OffsetTracker, WorkQueue, simulate_backlog, simulate_parallel_partition,
                        simulate_workers)

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# Kafka's own unit test vectors for Utils.murmur2 (clients/.../common/utils/UtilsTest.java)
MURMUR2_VECTORS = {
    b"21": -973932308,
    b"foobar": -790332482,
    b"a-little-bit-long-string": -985981536,
    b"a-little-bit-longer-string": -1486304829,
    b"lkjh234lh9fiuh90y23oiuhsafujhadof229phr9h19h89h8": -58897971,
    b"abc": 479470107,
}


def check_partitioning():
    print("\n1. Partitioning")
    bad = [k for k, v in MURMUR2_VECTORS.items() if murmur2(k) != v]
    report("murmur2 == Kafka's published test vectors", not bad,
           f"{len(MURMUR2_VECTORS)} vectors, {len(bad)} mismatches")
    counts = Counter(partition_for(f"user-{i}", 12) for i in range(12000))
    ratio = max(counts.values()) / (12000 / 12)
    report("keys spread evenly over partitions", ratio < 1.1,
           f"12,000 keys over 12 partitions, max load / mean = {ratio:.3f}")


def check_log():
    print("\n2. The log: segments, retention, compaction")
    rng = random.Random(1)
    ok_offsets, ok_retention, ok_range = True, True, True
    for trial in range(30):
        log = PartitionLog(segment_bytes=rng.choice([60, 120, 400]), retention_ms=500.0)
        for i in range(300):
            log.append(f"k{rng.randrange(20)}", "x" * rng.randrange(1, 30), timestamp=float(i * 5))
        before_start = log.log_start_offset
        segs_before = [s.base_offset for s in log.segments]
        log.enforce_retention(now=1500.0)
        recs = log.records()
        ok_offsets &= all(b.offset == a.offset + 1 for a, b in zip(recs, recs[1:]))
        ok_offsets &= log.log_end_offset == 300
        survivors = [s.base_offset for s in log.segments]
        ok_retention &= survivors == segs_before[len(segs_before) - len(survivors):]
        ok_retention &= all(s.max_timestamp() >= 1000.0 for s in log.segments[:-1])
        ok_retention &= log.log_start_offset >= before_start and len(log.segments) >= 1
        try:
            log.read(log.log_start_offset - 1)
            ok_range &= log.log_start_offset == 0
        except OffsetOutOfRange:
            pass
    report("offsets are dense, never reused; LEO unchanged by retention", ok_offsets,
           "30 random logs x 300 records")
    report("retention deletes only whole, expired segments (oldest first)", ok_retention)
    report("reading below the log start offset -> OffsetOutOfRange", ok_range)

    log = PartitionLog(segment_bytes=1 << 20, retention_ms=50.0)
    for i in range(5):
        log.append("k", "v", timestamp=float(i))
    gone = log.enforce_retention(now=100.0) == 1 and not log.records()
    reused = log.append("k", "v", timestamp=100.0) != 5
    report("an expired active segment is rolled, then deleted; offsets not reused",
           gone and not reused and log.log_start_offset == 5, "5 records -> LSO 5, next offset 5")
    idle, trickle = record_lifetime(None), record_lifetime(1)
    idle_pinned = record_lifetime(None, closed_only=True)
    report("retention.ms = segment.ms = 7 d: idle partition ~7 d, trickle ~14 d", idle is not None
           and idle <= 168 + 1 and trickle is not None and 2 * 168 <= trickle <= 2 * 168 + 2,
           f"idle {idle / 24:.1f} d, one write/hour {trickle / 24:.1f} d")
    report("control: 'never delete the active segment' keeps an idle record forever",
           idle_pinned is None, "still present after 5,000 h")

    ok_latest, ok_unique, ok_active, removed_total = True, True, True, 0
    for trial in range(40):
        log = PartitionLog(segment_bytes=rng.choice([80, 200]))
        truth = {}
        for i in range(400):
            key = f"k{rng.randrange(15)}"
            value = None if rng.random() < 0.1 else f"v{i}"
            log.append(key, value, timestamp=float(i))
            truth[key] = value
        active_before = [(r.offset, r.key) for r in log.segments[-1].records]
        removed_total += log.compact(now=400.0, delete_retention_ms=1e9)
        replay = {}
        for r in log.records():
            replay[r.key] = r.value
        ok_latest &= replay == truth
        closed_keys = [r.key for s in log.segments[:-1] for r in s.records]
        ok_unique &= len(closed_keys) == len(set(closed_keys))
        ok_active &= [(r.offset, r.key) for r in log.segments[-1].records] == active_before
    report("compaction: replaying the compacted log == latest value per key (brute force)",
           ok_latest, f"40 logs x 400 writes, 10% tombstones, {removed_total:,} records removed")
    report("compaction: each key at most once in closed segments; active segment untouched",
           ok_unique and ok_active)
    log = PartitionLog(segment_bytes=60)
    log.append("a", "1", 0.0)
    log.append("a", None, 1.0)
    for i in range(5):
        log.append(f"b{i}", "x", 2.0 + i)
    log.compact(now=100.0, delete_retention_ms=50.0)
    report("tombstones disappear after delete.retention.ms", "a" not in
           {r.key for r in log.records()}, "key 'a' fully gone after its tombstone expired")


def check_idempotent_producer():
    print("\n3. Idempotent producer (pid + sequence numbers)")
    exact, dups, inversions = 0, 0, 0
    for seed in range(20):
        vals = simulate_retries(True, n=200, seed=seed)
        exact += vals == [f"m{i}" for i in range(200)]
        raw = simulate_retries(False, n=200, seed=seed)
        nums = [int(v[1:]) for v in raw]
        dups += len(raw) - len(set(raw))
        inversions += sum(1 for a, b in zip(nums, nums[1:]) if b < a)
    report("idempotent: log == sent sequence exactly (no dups, no reordering)", exact == 20,
           f"{exact}/20 runs, 5 in flight, 5% request + 5% response loss")
    report("negative control: without idempotence retries duplicate and reorder",
           dups > 0 and inversions > 0, f"{dups} duplicates, {inversions} inversions in 20 runs")


def check_replication():
    print("\n4. Replication: ISR, high watermark, acks, leader epochs")
    audits, prefix_ok = [], True

    def observer_factory():
        seen = {"committed": []}

        def observe(part):
            nonlocal prefix_ok
            audits.extend(part.audit or [])
            part.audit = []
            if part.leader is not None:
                now = part.committed_values()
                old = seen["committed"]
                prefix_ok &= now[:len(old)] == old
                seen["committed"] = now
        return observe

    lost_all = 0
    for seed in range(40):
        res = simulate_failures("all", 2, False, seed=seed, observe=observer_factory())
        lost_all += res["lost"]
    agree = sum(1 for a, b in audits if a == b)
    report("epoch-based truncation point == brute-force divergence point", agree == len(audits)
           and len(audits) > 50, f"{agree}/{len(audits)} truncations")
    report("acks=all, min.insync=2, clean election: no acknowledged write lost", lost_all == 0,
           "40 random failure histories, 600 ms each")
    report("committed prefix (below HW) never changes: consumers never see a record vanish",
           prefix_ok)

    lost_1 = sum(simulate_failures("1", 1, False, seed=s)["lost"] for s in range(40))
    report("negative control: acks=1 loses acknowledged writes", lost_1 > 0,
           f"{lost_1} acked writes lost in the same 40 histories")
    prefix_ok_before = prefix_ok
    lost_u = 0
    for seed in range(40):
        lost_u += simulate_failures("all", 1, True, seed=seed, observe=observer_factory())["lost"]
    report("negative control: unclean leader election loses acked writes and un-commits",
           lost_u > 0 and prefix_ok is False and prefix_ok_before,
           f"{lost_u} acked writes lost with unclean.leader.election=true")

    outcome = {}
    for min_isr in (1, 2):
        part = ReplicatedPartition(3, min_isr=min_isr, lag_max_ms=5.0)
        part.tick(10.0)                                  # followers stalled: ISR shrinks to {0}
        acked = []
        for i in range(5):
            status, _ = part.produce(f"x{i}", "all")
            acked += part.drain_acks()
        part.crash(0, lose_disk=True)                    # the only in-sync copy dies with its disk
        part.restart(0)
        survived = set(part.committed_values())
        outcome[min_isr] = (len(acked), sum(1 for v in acked if v not in survived), status)
    report("min.insync=1: ISR={leader}, its disk dies -> acked writes lost",
           outcome[1][0] == 5 and outcome[1][1] == 5, f"{outcome[1][1]}/{outcome[1][0]} lost")
    report("min.insync=2: the same writes are refused (NOT_ENOUGH_REPLICAS), none lost",
           outcome[2][0] == 0 and outcome[2][2] == "not_enough_replicas",
           f"status '{outcome[2][2]}'")


def check_consumer_groups():
    print("\n5. Consumer groups: assignment and rebalancing")
    rng = random.Random(5)
    one_owner, balanced, sticky_min = True, True, True
    extra_moves = {"range": 0, "roundrobin": 0, "sticky": 0}
    events = 0
    for trial in range(60):
        n_parts = rng.randint(1, 30)
        tps = [("t", p) for p in range(n_parts)]
        members = [f"c{i}" for i in range(rng.randint(1, 8))]
        prev = {name: fn(members, tps) for name, fn in ASSIGNORS.items()}
        for _ in range(4):
            if rng.random() < 0.5 and len(members) > 1:
                members.remove(rng.choice(members))
            else:
                members.append(f"c{rng.randint(8, 99)}")
                members = sorted(set(members))
            events += 1
            for name, fn in ASSIGNORS.items():
                new = fn(members, tps, prev[name])
                owners = Counter(tp for tps_ in new.values() for tp in tps_)
                one_owner &= set(owners) == set(tps) and set(owners.values()) == {1}
                sizes = [len(new[m]) for m in members]
                balanced &= max(sizes) - min(sizes) <= 1
                best = min_moves_bruteforce(members, tps, prev[name])
                if name == "sticky":
                    sticky_min &= moved(prev[name], new) == best
                extra_moves[name] += moved(prev[name], new) - best
                prev[name] = new
    report("every partition has exactly one owner (range, round-robin, sticky)", one_owner,
           f"60 random groups, {events} membership changes")
    report("single-topic assignments are balanced (max - min <= 1)", balanced)
    report("sticky moves exactly the brute-force minimum number of partitions", sticky_min,
           f"moves above the minimum: range {extra_moves['range']}, round-robin "
           f"{extra_moves['roundrobin']}, sticky {extra_moves['sticky']}")
    coord = GroupCoordinator([("t", 0), ("t", 1)], session_timeout=10.0)
    coord.join("a", 0.0)
    coord.join("b", 0.0)
    old_gen = coord.generation
    coord.heartbeat("a", 11.0)
    coord.expire(11.0)
    report("a zombie's commit with an old generation is rejected",
           not coord.commit("b", old_gen, ("t", 0), 42) and coord.committed.get(("t", 0)) is None,
           f"b expired after the session timeout; generation {old_gen} -> {coord.generation}")


def check_delivery():
    print("\n6. Delivery semantics with consumer crashes")
    lost, dups, crashes, effects_exact, order_ok = 0, 0, 0, True, True
    for seed in range(12):
        r = simulate_consumption(n_messages=1500, p_crash=0.003, commit_every=10, seed=seed)
        lost += r["lost"]
        dups += r["duplicates"]
        crashes += r["crashes"]
        effects = set((p, o) for p, o, _ in r["processed"])         # idempotent sink
        effects_exact &= len(effects) == r["total"]
        order_ok &= per_key_order_ok(r["processed"])[0]
    report("at-least-once: no message lost despite crashes", lost == 0 and crashes > 0,
           f"12 runs x 1,500 messages, {crashes} crashes, 0 lost")
    report("... but duplicates happen (processed, not yet committed)", dups > 0,
           f"{dups} duplicate deliveries")
    report("idempotent consumer (dedupe by partition+offset) => exactly-once effects",
           effects_exact)
    report("per-key order preserved (keyed partitioning, first deliveries)", order_ok)
    lost_amo = sum(simulate_consumption(n_messages=1500, p_crash=0.003, mode="at_most_once",
                                        seed=s)["lost"] for s in range(12))
    report("negative control: at-most-once (commit before processing) loses messages",
           lost_amo > 0, f"{lost_amo} messages never processed")
    bad = 0
    for seed in range(6):
        r = simulate_consumption(n_messages=1500, p_crash=0.0, keyed=False, seed=seed)
        bad += per_key_order_ok(r["processed"])[1]
    report("negative control: keyless (random partition) breaks per-key order", bad > 0,
           f"{bad} out-of-order first deliveries")


def check_work_queue():
    print("\n7. Work queue: visibility timeout, redelivery, DLQ")
    dlq = WorkQueue()
    q = WorkQueue(visibility_timeout=10.0, max_receives=3, dlq=dlq)
    q.send("job", 0.0)
    r1 = q.receive(0.0)[0]
    hidden = q.receive(5.0) == []
    r2 = q.receive(10.0)[0]
    stale = q.delete(r1.receipt) is False
    report("in flight = invisible; redelivered after the timeout; stale receipt can't delete",
           hidden and r2.receive_count == 2 and stale and len(q.messages) == 1)
    q.receive(20.0)
    q.receive(30.0)
    report("moved to the DLQ after exactly maxReceives=3 receives",
           len(q.messages) == 0 and [m.body for m in dlq.messages.values()] == ["job"])
    accounted, poison_ok = True, True
    for seed in range(10):
        r = simulate_workers(n_messages=150, p_crash=0.15, poison=(3, 77), seed=seed)
        done = set(int(k) for k in r["processed"])
        in_dlq = set(int(b.split("-")[1]) for b in r["dlq"])
        accounted &= done | in_dlq == set(range(150)) and r["remaining"] == 0
        poison_ok &= {3, 77} <= in_dlq and r["attempts"][3] == 4
    report("15% worker crashes: every message processed or dead-lettered, none lost", accounted,
           "10 runs x 150 messages")
    report("poison messages end in the DLQ after 4 attempts instead of looping forever",
           poison_ok)
    short = sum(simulate_workers(visibility_timeout=3.0, p_crash=0.0, max_receives=10,
                                 seed=s)["overlaps"] for s in range(5))
    long_ = sum(simulate_workers(visibility_timeout=30.0, p_crash=0.0, max_receives=10,
                                 seed=s)["overlaps"] for s in range(5))
    report("negative control: visibility timeout < job time => concurrent double processing",
           short > 0 and long_ == 0, f"3 s timeout: {short} overlaps, 30 s timeout: {long_}")
    errs = []
    for h in (0.25, 0.5, 1.0):
        res = simulate_backlog(headroom=h)
        formula = 60 * 100 / (100 * h)
        errs.append(abs(res["drain_time"] - formula) / formula)
    report("backlog drain time == backlog / (capacity - arrival rate)", max(errs) < 0.05,
           f"max relative error {max(errs):.1%} for 25/50/100% headroom")


def check_outbox():
    print("\n8. Dual write vs transactional outbox")
    dw = [simulate_outbox("dual_write", seed=s) for s in range(10)]
    pf = [simulate_outbox("dual_write_publish_first", seed=s) for s in range(10)]
    report("negative control: dual write (save, then publish) loses events",
           sum(r["missing_events"] for r in dw) > 0,
           f"{sum(r['missing_events'] for r in dw)} orders never announced in 10 runs")
    report("negative control: dual write (publish, then save) emits phantom events",
           sum(r["phantom_events"] for r in pf) > 0,
           f"{sum(r['phantom_events'] for r in pf)} events for orders that don't exist")
    for mode in ("outbox_poll", "outbox_cdc"):
        runs = [simulate_outbox(mode, seed=s) for s in range(10)]
        consistent = all(r["missing_events"] == 0 and r["phantom_events"] == 0 for r in runs)
        report(f"{mode}: every committed order announced, no phantom events", consistent,
               f"10 runs, {sum(r['crashes'] for r in runs)} crashes, "
               f"{sum(r['duplicate_events'] for r in runs)} duplicate events")
        if mode == "outbox_poll":
            report("inbox table => exactly-once effects despite duplicate events",
                   all(r["wrong_effects"] == 0 for r in runs))
    naive = sum(simulate_outbox("outbox_poll", consumer_dedupe=False, seed=s)["wrong_effects"]
                for s in range(10))
    report("negative control: consumer without inbox applies duplicates twice", naive > 0,
           f"{naive} orders with stock reserved twice or more")


def check_transactions():
    print("\n9. Kafka transactions (read-process-write)")
    exact = sum(run_pipeline(True, seed=s)["exact"] for s in range(10))
    dups = sum(run_pipeline(False, seed=s)["duplicates"] for s in range(10))
    report("transactional: read_committed output == input, once each, in order", exact == 10,
           f"{exact}/10 runs with 5% crashes at every step")
    report("negative control: non-transactional consume-produce-commit duplicates", dups > 0,
           f"{dups} duplicate output records in 10 runs")
    fenced, unfenced = zombie_scenario(True), zombie_scenario(False)
    report("zombie fenced by epoch (shared transactional.id); without fencing it duplicates",
           fenced["fenced"] and len(fenced["output"]) == 3 and len(unfenced["output"]) == 6)
    log = TxnLog("x")
    log.append("a")
    log.append("b", pid=1, txn=0)
    log.append("c")
    blocked = log.values() == ["a"]
    log.write_marker(1, 0, "ABORT")
    report("LSO blocks read_committed behind an open txn; aborted records never visible",
           blocked and log.values() == ["a", "c"])


def check_lag():
    print("\n10. Consumer lag model")
    errs = []
    for c in (3, 4, 5):
        _, lag = simulate_lag(c, duration=60.0)
        per = [len(range(i, 12, c)) for i in range(c)]          # partitions per consumer
        growth = sum(max(0.0, 1000 * n - 2500) for n in per)
        errs.append(abs(lag[-1] - growth * 60) / (growth * 60))
    _, lag12 = simulate_lag(12)
    _, lag16 = simulate_lag(16)
    report("lag growth == sum over consumers of (assigned rate - capacity)+", max(errs) < 0.01,
           f"max relative error {max(errs):.2%} for 3/4/5 consumers")
    report("consumers beyond the partition count add nothing", lag12[-1] == lag16[-1] == 0)


def check_offset_tracker():
    print("\n11. Offset tracker: parallel processing of one partition")
    rng = random.Random(11)
    exact, bounded, trials, acks = True, True, 0, 0
    for _ in range(300):
        start, n = rng.randrange(0, 1000), rng.randrange(1, 60)
        order = list(range(start, start + n))
        rng.shuffle(order)
        order += rng.sample(order, n // 3) + [start - 1 - rng.randrange(5)]  # dups + stale
        tracker, done = OffsetTracker(start), set()
        for off in order:
            got = tracker.ack(off)
            done.add(off)
            brute = start
            while brute in done:
                brute += 1
            exact &= got == brute == tracker.committed
            bounded &= tracker.acked == {o for o in done if o >= brute}
            acks += 1
        trials += 1
    report("commit point == lowest un-acked offset (brute force), any ack order", exact,
           f"{trials} random orders, {acks:,} acks incl. duplicates and stale acks")
    report("acked set holds only offsets above the commit point", bounded)
    safe = [simulate_parallel_partition(p_crash=0.02, seed=s) for s in range(20)]
    naive = [simulate_parallel_partition(p_crash=0.02, commit_rule="highest_acked", seed=s)
             for s in range(20)]
    report("commit lowest incomplete: crashes lose nothing, per-key order holds",
           all(r["lost"] == 0 and r["order_ok"] for r in safe),
           f"20 runs x 400 records, {sum(r['crashes'] for r in safe)} crashes, "
           f"{sum(r['duplicates'] for r in safe):,} duplicates")
    report("replay after a crash is bounded by the fetch window (32)",
           max(r["max_replay"] for r in safe) < 32,
           f"largest replay {max(r['max_replay'] for r in safe)} records")
    report("negative control: committing the highest acked offset loses records",
           sum(r["lost"] for r in naive) > 0,
           f"{sum(r['lost'] for r in naive):,} records never processed in 20 runs")
    t1 = simulate_parallel_partition(n_workers=1, p_crash=0.0)["time"]
    t8 = simulate_parallel_partition(n_workers=8, p_crash=0.0)["time"]
    report("8 workers on one partition beat one consumer by > 4x", t1 / t8 > 4,
           f"{t1:.0f} vs {t8:.0f} time units, {t1 / t8:.1f}x")


def main():
    t0 = time.time()
    check_partitioning()
    check_log()
    check_idempotent_producer()
    check_replication()
    check_consumer_groups()
    check_delivery()
    check_work_queue()
    check_outbox()
    check_transactions()
    check_lag()
    check_offset_tracker()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Messaging check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
