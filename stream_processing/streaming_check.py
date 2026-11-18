"""
Correctness checks for everything in stream_processing/: every engine is compared with a
brute-force or batch reference over many seeded random inputs, and each guarantee has a
negative control that shows the test has teeth.

  1. MapReduce == single-threaded reference (word count, inverted index, joins), with and
     without combiners, under worker deaths and flaky tasks; salting fixes skew; backup tasks
     cut the straggler tail; a non-deterministic partitioner and a non-atomic commit FAIL
  2. Windows: event-time windows over out-of-order streams == the batch answer (tumbling,
     sliding, sessions with late merges and retractions); the side output is exactly the
     events the watermark + allowed lateness say are too late; firing order invariants;
     processing-time windows FAIL
  3. Joins: interval join == nested loops with bounded state; temporal "as of" join == brute
     force; a processing-time lookup join FAILS
  4. Checkpoints: crash anywhere, restore, replay => committed output and state identical to
     a run without crashes (exactly-once); no barrier alignment and a non-transactional sink
     FAIL
  5. Backpressure: a bounded buffer never overflows and loses no throughput
  6. Lakehouse table (lakehouse.py): concurrent writers on a put-if-absent log never lose a
     commit; conflicting updates/overwrites are rejected and re-executed; the result equals a
     serial replay (Serializable: log order; WriteSerializable: blind appends may move later);
     time travel, checkpoints and mid-run snapshot reads match the reference; vacuum (age-based
     retention keeps recent versions and in-flight writers' staged files), a schema change
     fails concurrent writers, compaction, idempotent streaming writes, data skipping and
     Z-order; skipping conflict checks, a last-writer-wins "latest" pointer and a vacuum
     retention shorter than a running transaction FAIL

Run:
    python stream_processing/streaming_check.py
"""
from __future__ import annotations

import random
import re
import time
from collections import Counter, defaultdict

from checkpoint import exactly_once, make_log, run_job as run_pipeline
from lakehouse import (COLS, DeltaTable, FileNotFound, ObjectStore, hourly_updates, log_order,
                       optimize, pointer_race, replay_ops, run_concurrent, scan, skipping_table,
                       small_files, stream_sink, table_rows, vacuum, vacuum_during_write,
                       write_layout, write_serializable_order)
from mapreduce import (Job, broadcast_join, inverted_index, make_corpus, make_join_tables,
                       nested_loop_join, reduce_side_join, run_job, salted_join,
                       salted_join_input, simulate_makespan, tag_join_input, wc_map, wc_reduce,
                       word_count)
from stream import (Event, SessionWindows, SlidingWindows, TumblingWindows, batch_windows,
                    brute_interval_join, brute_temporal_join, interval_join, lookup_join_now,
                    make_rate_updates, make_stream, materialize, predict_late,
                    processing_time_windows, run_operator, simulate_backpressure,
                    temporal_join)

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def check_mapreduce():
    print("\n1. MapReduce: map, sort-based shuffle, combine, reduce, re-execution")
    docs = make_corpus(n_docs=300, seed=4)
    ref = Counter(w for _, text in docs for w in text.split())
    out, plain = run_job(word_count(False), docs, n_map=10, n_reduce=4)
    report("word count == Counter over the whole corpus", dict(out) == dict(ref)
           and len(out) == len(ref), f"{len(ref)} distinct words, {sum(ref.values()):,} tokens")
    out, comb = run_job(word_count(True), docs, n_map=10, n_reduce=4)
    report("combiner: same output, far less shuffle", dict(out) == dict(ref),
           f"shuffled records {plain.shuffle_records:,} -> {comb.shuffle_records:,} "
           f"({1 - comb.shuffle_records / plain.shuffle_records:.0%} less)")

    rng = random.Random(7)
    ok, attempts, reexec = True, 0, 0
    for trial in range(20):
        n_map, n_red, n_w = rng.randint(3, 12), rng.randint(1, 6), rng.randint(2, 6)
        out, st = run_job(word_count(rng.random() < 0.5), docs, n_map=n_map, n_reduce=n_red,
                          n_workers=n_w, dead_workers=rng.sample(range(n_w), rng.randint(0, 1)),
                          flaky_maps=rng.sample(range(n_map), 2),
                          flaky_reduces=[rng.randrange(n_red)])
        ok &= dict(out) == dict(ref) and len(out) == len(ref)
        attempts += st.map_attempts - n_map
        reexec += st.reexecuted_maps
    report("worker deaths + flaky tasks: output unchanged (re-execution is safe)", ok,
           f"20 random jobs, {attempts} extra map attempts, {reexec} completed maps lost "
           f"with their worker")

    out, _ = run_job(inverted_index(), docs, n_map=6, n_reduce=5)
    idx = defaultdict(set)
    for doc_id, text in docs:
        for w in text.split():
            idx[w].add(doc_id)
    report("inverted index == brute force", {w: sorted(d) for w, d in idx.items()} == dict(out),
           f"{len(out)} terms, longest posting list {max(len(v) for _, v in out)} docs")

    users, clicks = make_join_tables(zipf_s=1.2)
    truth = sorted(nested_loop_join(users, clicks))
    out, skew = run_job(reduce_side_join(), tag_join_input(users, clicks), n_reduce=8)
    report("reduce-side join == nested-loop join; broadcast join == nested-loop join",
           sorted(out) == truth and sorted(broadcast_join(users, clicks)) == truth,
           f"{len(truth):,} joined rows")
    hot = [u for u, _ in Counter(u for _, u in clicks).most_common(4)]
    out2, salted = run_job(salted_join(), salted_join_input(users, clicks, hot, 8), n_reduce=8)
    mm = lambda s: max(s.partition_sizes) / (sum(s.partition_sizes) / len(s.partition_sizes))
    report("salting the 4 hottest keys: same rows, flatter reducers",
           sorted(out2) == truth and mm(salted) < mm(skew),
           f"max/mean reducer input {mm(skew):.2f} -> {mm(salted):.2f}")

    plain_t = [simulate_makespan(400, 50, seed=s, slow_frac=0.05) for s in range(10)]
    backup_t = [simulate_makespan(400, 50, seed=s, slow_frac=0.05, backup=True)
                for s in range(10)]
    ideal = [simulate_makespan(400, 50, seed=s) for s in range(10)]
    report("backup tasks cut the straggler tail (400 tasks, 50 workers, 5% 5x-slow)",
           sum(backup_t) < sum(plain_t) and all(b <= p + 1e-9 for b, p in zip(backup_t, plain_t)),
           f"mean makespan {sum(plain_t) / 10:.2f} -> {sum(backup_t) / 10:.2f} task-times; "
           f"no stragglers {sum(ideal) / 10:.2f}")

    salt = random.Random(3)
    broken = Job("per-worker hash", wc_map, wc_reduce, partitioner=lambda k, n: salt.randrange(n))
    out, _ = run_job(broken, docs, n_map=10, n_reduce=4)
    split_keys = sum(1 for c in Counter(w for w, _ in out).values() if c > 1)
    report("negative control: inconsistent partitioner splits keys across reducers",
           split_keys > 0 and dict(out) != dict(ref),
           f"{split_keys} words emitted by more than one reducer, with partial counts")
    out, _ = run_job(word_count(True), docs, n_map=6, n_reduce=4, flaky_reduces=[1],
                     atomic_commit=False)
    dup = len(out) - len(set(w for w, _ in out))
    report("negative control: non-atomic reducer commit publishes duplicates", dup > 0,
           f"{dup} duplicate rows from the failed attempt's partial file")


def emit_order_ok(emits, sessions=False):
    """Per window the changelog must read early* on_time late*, or late+ for a window that was
    first created by a late event; sessions may end with one retract (merged away)."""
    seq = defaultdict(str)
    code = {"early": "e", "on_time": "o", "late": "l", "retract": "r"}
    for e in emits:
        seq[(e.key, e.window)] += code[e.kind]
    pat = re.compile(r"^(e*o|l)l*r?$" if sessions else r"^(e*o|l)l*$")
    return all(pat.match(s) or (sessions and s == "r") for s in seq.values())


def check_windows():
    print("\n2. Event-time windows, watermarks, lateness and side outputs")
    ok, n_win, disorder = True, 0, 0
    for seed in range(6):
        evs = make_stream(n=1500, max_delay_ms=3000, seed=seed)
        disorder += sum(1 for a, b in zip(evs, evs[1:]) if b.event_time < a.event_time)
        for win in (TumblingWindows(1000), SlidingWindows(3000, 1000)):
            op = run_operator(evs, win, max_delay_ms=3000)
            truth = batch_windows(evs, win)
            ok &= materialize(op.emits) == truth and not op.side_output
            n_win += len(truth)
    report("tumbling + sliding over out-of-order streams == batch (watermark >= max delay)",
           ok, f"6 streams, {disorder:,} out-of-order arrivals, {n_win:,} windows")

    ok, n_sess, n_retract = True, 0, 0
    for seed in range(6):
        evs = make_stream(n=600, mean_gap_ms=150, keys=("a", "b"), seed=seed)
        truth = batch_windows(evs, SessionWindows(400))
        big = run_operator(evs, SessionWindows(400), max_delay_ms=20000)
        lazy = run_operator(evs, SessionWindows(400), max_delay_ms=300,
                            allowed_lateness_ms=10 ** 6)
        ok &= materialize(big.emits) == truth and materialize(lazy.emits) == truth
        ok &= emit_order_ok(lazy.emits, sessions=True)
        n_sess += len(truth)
        n_retract += sum(1 for e in lazy.emits if e.kind == "retract")
    report("session windows merge == batch sessionization, incl. late merges", ok and
           n_retract > 0, f"{n_sess} sessions; with a 300 ms watermark, {n_retract} fired "
           f"sessions were merged by late events and retracted")

    ok, order_ok, dropped, total, kinds = True, True, 0, 0, Counter()
    for seed in range(8):
        evs = make_stream(n=1500, seed=100 + seed)
        for win in (TumblingWindows(2000), SlidingWindows(4000, 2000)):
            d, lateness = (seed % 4) * 400, (seed % 3) * 2000
            op = run_operator(evs, win, d, lateness, early_every_ms=500)
            want_ids, want_view = predict_late(evs, win, d, lateness)
            ok &= sorted(e.eid for e in op.side_output) == sorted(want_ids)
            ok &= materialize(op.emits) == want_view
            order_ok &= emit_order_ok(op.emits)
            dropped += len(want_ids)
            total += len(evs)
            kinds.update(e.kind for e in op.emits)
    report("side output == exactly the events past watermark + allowed lateness", ok,
           f"{dropped}/{total:,} events dropped; final view == brute-force spec; "
           f"16 (watermark, lateness, window) settings")
    report("firing order per window: early* on_time late* (nothing after purge)", order_ok,
           f"{kinds['early']:,} early, {kinds['on_time']:,} on-time, {kinds['late']} late "
           f"firings")

    evs = make_stream(n=3000, seed=1)
    win = TumblingWindows(5000)
    truth = batch_windows(evs, win)
    wrong = processing_time_windows(evs, win)
    bad = sum(1 for k in truth if wrong.get(k) != truth[k])
    report("negative control: processing-time windows miscount under out-of-order arrival",
           bad > len(truth) // 2, f"{bad}/{len(truth)} windows wrong")


def check_joins():
    print("\n3. Stream-stream and stream-table joins")
    ok, pairs, peak, total = True, 0, 0, 0
    for seed in range(4):
        imps = make_stream(n=700, mean_gap_ms=40, max_delay_ms=2000, seed=seed)
        clicks = [Event(10000 + e.eid, e.key, e.value, e.event_time + 30 * (e.eid % 50),
                        e.arrival + 30 * (e.eid % 50)) for e in imps if e.eid % 3 == 0]
        clicks.sort(key=lambda e: (e.arrival, e.eid))
        got, pk = interval_join(imps, clicks, 0, 1000, max_delay_ms=2000)
        want = brute_interval_join(imps, clicks, 0, 1000)
        ok &= sorted(got) == sorted(want)
        pairs += len(want)
        peak = max(peak, pk)
        total = len(imps) + len(clicks)
    report("interval join (click within 1 s after impression) == nested loops", ok,
           f"{pairs:,} pairs over 4 streams; peak buffered {peak} of {total} events")

    orders = make_stream(n=1500, mean_gap_ms=40, max_delay_ms=800, seed=9)
    rates = make_rate_updates(max_delay_ms=800)
    got, peak_v = temporal_join(orders, rates, max_delay_ms=800)
    want = brute_temporal_join(orders, rates)
    report("temporal (as-of event time) join == brute force", got == want,
           f"{len(orders):,} orders, {len(rates)} rate updates, peak {peak_v} versions kept")
    naive = lookup_join_now(orders, rates)
    bad = sum(1 for k in want if naive[k] != want[k])
    report("negative control: lookup of the current value at arrival is wrong", bad > 0,
           f"{bad}/{len(orders)} orders priced with the wrong version ({bad / len(orders):.1%})")


def check_checkpoints():
    print("\n4. Checkpoint barriers, crash, restore, replay")
    log = make_log(n_partitions=3, per_partition=120, seed=2)
    base = run_pipeline(log, seed=0)
    report("no crash: committed output == batch answer", exactly_once(base, log),
           f"{len(base.committed)} rows, {base.checkpoints} checkpoints")
    variants = (("aligned barriers + transactional sink", True, "transactional"),
                ("aligned barriers + idempotent sink", True, "idempotent"),
                ("NO alignment + transactional sink", False, "transactional"),
                ("aligned barriers + direct (non-transactional) sink", True, "direct"))
    for name, align, sink in variants:
        bad, replayed, restores = 0, 0, 0
        for trial in range(15):
            rng = random.Random(trial)
            crashes = sorted(rng.sample(range(100, 1100), rng.randint(1, 2)))
            r = run_pipeline(log, seed=trial, align=align, sink=sink, crash_at=crashes)
            bad += not exactly_once(r, log)
            replayed += r.replayed
            restores += r.restores
        should_pass = align and sink != "direct"
        label = name if should_pass else "negative control: " + name
        report(f"{label}: {'exactly-once' if should_pass else 'breaks'} after crashes",
               bad == 0 if should_pass else bad > 0,
               f"{bad}/15 runs wrong, {restores} restores, {replayed / 15:.0f} records "
               f"replayed per run")


def check_backpressure():
    print("\n5. Backpressure")
    free = simulate_backpressure(buffer_cap=None)
    capped = simulate_backpressure(buffer_cap=1000)
    report("bounded buffer never overflows; the backlog moves to the durable log",
           max(capped["queue"]) <= 1000 and capped["processed"] == free["processed"],
           f"peak in-memory queue {max(free['queue']):,} -> {max(capped['queue']):,}; "
           f"peak log lag {max(capped['lag']):,}; processed {capped['processed']:,} both ways")


def check_lakehouse():
    print("\n6. Lakehouse table: transaction log, optimistic concurrency, snapshots")
    ok, rebases = True, 0
    for seed in range(8):
        res = run_concurrent(n_writers=8, ops_per_writer=5, seed=seed, mix={"append": 1.0})
        versions = [h["version"] for h in res.table.history()]
        ok &= table_rows(res.table) == replay_ops(list(res.ops.values()))
        ok &= versions == list(range(41)) and res.stats["committed"] == 40
        ok &= res.stats["re-executions"] == 0
        rebases += res.stats["log write attempts"] - res.stats["committed"]
    report("8 concurrent blind appenders: no commit lost, versions 0..40 contiguous", ok,
           f"8 runs x 40 appends; {rebases} lost put-if-absent races, each rebased without "
           f"rewriting data")

    ok_final, ok_tt, ok_ckpt, ok_reads, n_ver, n_reads, stats = True, True, True, True, 0, 0, Counter()
    for seed in range(10):
        res = run_concurrent(seed=seed, isolation="serializable", n_readers=2)
        stats.update(res.stats)
        hist = res.table.history()
        prefix = lambda v: [res.ops[h["opId"]] for h in hist[:v + 1] if h.get("opId")]
        ok_final &= table_rows(res.table) == replay_ops(log_order(res))
        ids = [h["opId"] for h in hist if h.get("opId")]
        ok_final &= len(ids) == len(set(ids))
        for v in range(len(hist)):
            rows = table_rows(res.table, v)
            ok_tt &= rows == replay_ops(prefix(v))
            ok_ckpt &= rows == table_rows(res.table, v, use_checkpoints=False)
            n_ver += 1
        for v, rows in res.reads:
            ok_reads &= rows == replay_ops(prefix(v))
            n_reads += 1
    conflicts = {k: v for k, v in stats.items() if k.startswith("Concurrent")}
    report("Serializable: append/update/overwrite/compact == serial replay in log order",
           ok_final and conflicts, f"10 runs, {stats['committed']} commits; conflicts rejected "
           f"and re-executed: " + ", ".join(f"{k} {v}" for k, v in sorted(conflicts.items())))
    report("time travel: every version == serial replay of its log prefix", ok_tt,
           f"{n_ver} versions")
    report("checkpoint every 10 commits + log tail == full log replay", ok_ckpt,
           f"{n_ver} versions reconstructed both ways")
    report("snapshot reads stay consistent while writers commit and compact", ok_reads,
           f"{n_reads} readers reading file by file mid-run saw exactly their version")

    ok, moved, differ = True, 0, 0
    for seed in range(10):
        res = run_concurrent(seed=seed, isolation="write_serializable")
        order, m = write_serializable_order(res)
        ok &= table_rows(res.table) == replay_ops(order)
        moved += m
        differ += table_rows(res.table) != replay_ops(log_order(res))
    report("WriteSerializable: == serial replay with unseen blind appends moved later",
           ok and moved > 0, f"{moved} appends serialized after a writer that committed later; "
           f"{differ}/10 final tables differ from log-order replay")

    bad, dups = 0, 0
    for seed in range(10):
        res = run_concurrent(seed=seed, isolation="serializable", check_conflicts=False)
        rows = table_rows(res.table)
        dups += sum(c - 1 for c in Counter(r[1] for r in rows).values() if c > 1)
        bad += rows != replay_ops(log_order(res))
    report("negative control: rebasing without conflict checks corrupts the table", bad > 0,
           f"{bad}/10 runs wrong, {dups} duplicated rows (lost updates and overwrites)")

    cas = [pointer_race(cas=True, seed=s) for s in range(5)]
    lww = [pointer_race(cas=False, seed=s) for s in range(5)]
    report("Iceberg-style pointer with compare-and-swap keeps every append",
           all(g == w for g, w, _ in cas), f"{sum(g for g, _, _ in cas)}/"
           f"{sum(w for _, w, _ in cas)} appends, {sum(r for _, _, r in cas)} CAS retries")
    report("negative control: last-writer-wins PUT of the 'latest' pointer loses commits",
           sum(g for g, _, _ in lww) < sum(w for _, w, _ in lww),
           f"{sum(g for g, _, _ in lww)}/{sum(w for _, w, _ in lww)} appends survive")

    got, want = stream_sink(use_txn=True)
    dup, _ = stream_sink(use_txn=False)
    report("idempotent streaming sink: replayed epochs commit once (txn appId/version)",
           got == want and dup > want, f"{got}/{want} rows with txn ids; {dup - want} "
           f"duplicate rows without")

    t = hourly_updates(200)
    latest = t.latest_version()
    before = [table_rows(t, v) for v in range(latest + 1)]
    try:
        vacuum(t, retention_hours=24)
        refused = False
    except ValueError:
        refused = True
    deleted = vacuum(t)                               # 168 h at hour 200: cutoff = hour 32
    kept_ok = all(table_rows(t, v) == before[v] for v in range(32, latest + 1))
    broken = 0
    for v in range(32):
        try:
            table_rows(t, v)
        except FileNotFound:
            broken += 1
    report("vacuum (168 h): versions of the last 7 days intact; older time travel fails loudly",
           kept_ok and broken > 0 and refused,
           f"{deleted} files deleted at hour 200; versions 32-{latest} readable, {broken} older "
           f"raise FileNotFound; a 24 h retention is refused without the override")
    safe_status, safe_ok = vacuum_during_write(retention_hours=168)
    bad_status, bad_ok = vacuum_during_write(retention_hours=1)
    report("vacuum never deletes a running writer's staged file (age < retention)",
           safe_status == "committed" and safe_ok, "3 h transaction, vacuum at hour 2")
    report("negative control: 1 h retention deletes the staged file; the commit is unreadable",
           bad_status == "committed" and not bad_ok,
           "the log commits a file that no longer exists: FileNotFound on every read")

    t = DeltaTable(ObjectStore(), root="schema")
    t.create()
    alter, app = t.begin(operation="ALTER", opId=1, day="d0"), t.begin(operation="WRITE",
                                                                         opId=2, day="d0")
    alter.set_schema(list(COLS) + ["country"])
    app.write_file([("d0", 1, 2, 3, 0)])
    for txn in (alter, app):
        for _ in txn.commit():
            pass
    report("a concurrent schema change fails even a blind append (MetadataChanged)",
           alter.status == "committed" and app.status == "MetadataChanged",
           f"ALTER {alter.status}, append {app.status}")

    small = small_files()[-1][1]
    compacted = small_files(compact_every=10)[-1][1]
    ok = True
    for seed in range(3):
        res = run_concurrent(seed=seed, mix={"append": 1.0})
        rows = table_rows(res.table)
        for day in ("d0", "d1"):
            optimize(res.table, day, target_rows=50)
        ok &= table_rows(res.table) == rows
    report("compaction (OPTIMIZE) keeps the rows, shrinks the files a scan opens", ok and
           compacted < small, f"60 streaming commits x 8 files: {small} files -> {compacted} "
           f"with OPTIMIZE every 10 commits")

    rng = random.Random(5)
    rows = [("d0", i, rng.randrange(1024), rng.randrange(1024), 0) for i in range(5000)]
    ok = True
    for layout in ("random", "x", "zorder"):
        table = write_layout(rows, layout, rows_per_file=100)
        for _ in range(20):
            col, lo = rng.choice(("x", "y")), rng.randrange(1000)
            ok &= scan(table, col, lo, lo + 24)[0] == scan(table, col, lo, lo + 24, False)[0]
    share = skipping_table()
    report("data skipping with min/max stats never changes a query's result", ok,
           "60 range queries over 3 layouts == full scan")
    report("Z-order: both columns skip files; a linear sort helps only its own column",
           share["zorder"]["y"] < share["x"]["y"] and share["x"]["x"] < share["zorder"]["x"]
           < share["random"]["x"], f"files read for x / y predicates: random "
           f"{share['random']['x']:.0%} / {share['random']['y']:.0%}, sort by x "
           f"{share['x']['x']:.0%} / {share['x']['y']:.0%}, Z-order "
           f"{share['zorder']['x']:.0%} / {share['zorder']['y']:.0%}")


def main():
    t0 = time.time()
    check_mapreduce()
    check_windows()
    check_joins()
    check_checkpoints()
    check_backpressure()
    check_lakehouse()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Stream processing check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
