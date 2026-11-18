"""
Correctness checks for everything in storage_engines/: each engine is compared with a Python
dict (the reference) over thousands of random operations, crashed at random disk operations
and recovered, and checked against formulas and structural invariants. Negative controls prove
the tests have teeth: a WAL without fsync, an engine without a WAL, a compaction that drops
tombstones too early and a B+tree that never rebalances must all FAIL the same tests.

  1. Bloom filter: no false negatives; measured FPR ~= (1 - e^(-kn/m))^k; serialization
  2. Bitcask log (log_kv.py): == dict, merge, restart from hint files, crash recovery
  3. LSM-tree (lsm.py): == dict over 20k put/get/delete/scan ops (leveled and tiered); level
     shape invariants; tombstones gone from the bottom level; early tombstone drop resurrects
  4. Crash recovery: crash at a random disk op (inside WAL appends, flushes, compactions,
     manifest swaps), recover == a state between the last durable op and the op in flight;
     torn WAL tails detected by CRC; negative controls without fsync / without a WAL
  5. B+tree (btree.py): == dict over random ops for several orders; invariants (sorted, all
     leaves at one depth, occupancy, leaf chain); fill factor ~= ln 2; bulk load; height bound
  6. Column store (columnar.py): encodings round-trip; column query == row query, fewer bytes
  7. Real files: the LSM on RealDisk survives a close/reopen
  8. LSM snapshots (lsm_snapshots.py): reads at a snapshot == a copy taken then; compaction keeps
     exactly the versions some snapshot can see; ignoring snapshots breaks them (negative control)

ARIES-style recovery of an update-in-place page store has its own check: recovery_check.py.

Run:
    python storage_engines/storage_check.py
"""
from __future__ import annotations

import math
import os
import random
import shutil
import time

from bloom import BloomFilter, measure_fpr
from btree import BPlusTree, height_formula
from columnar import (ColumnStore, RowStore, bitpack, bitunpack, delta_varint_decode,
                      delta_varint_encode, dict_encode, make_events, rle_decode, rle_encode)
from disk import Crash, RealDisk, SimDisk
from log_kv import LogKV
from lsm import TOMB, LSMTree
from lsm_snapshots import SnapshotLSM

RESULTS = []
CRASH_SITES = {}
HERE = os.path.dirname(os.path.abspath(__file__))


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def random_ops(n: int, key_space: int, seed: int, scans: bool = True) -> list:
    rng = random.Random(seed)
    ops = []
    for i in range(n):
        k = "k%05d" % rng.randrange(key_space)
        r = rng.random()
        if r < 0.50:
            ops.append(("put", k, "v%d-%s" % (i, "x" * rng.randrange(30))))
        elif r < 0.60:
            ops.append(("del", k, None))
        elif r < 0.95 or not scans:
            ops.append(("get", k, None))
        else:
            ops.append(("scan", k, "k%05d" % (int(k[1:]) + rng.randrange(1, 60))))
    return ops


def all_items(db) -> dict:
    return dict(db.scan("", "~"))


def apply(model: dict, op) -> None:
    kind, k, v = op
    if kind == "put":
        model[k] = v
    elif kind == "del":
        model.pop(k, None)


# --------------------------------------------------------------------------- 1
def check_bloom():
    print("\n1. Bloom filter")
    rng = random.Random(0)
    bf = BloomFilter.for_capacity(3000, 10)
    keys = [b"key-%d" % rng.getrandbits(40) for _ in range(3000)]
    for k in keys:
        bf.add(k)
    fn = sum(not bf.might_contain(k) for k in keys)
    report("no false negatives", fn == 0, f"{fn} of {len(keys):,} inserted keys missed")
    worst = 0.0
    detail = []
    for bpk in (4, 8, 12):
        got, want, k = measure_fpr(bpk, n=4000, probes=40000, seed=bpk)
        worst = max(worst, abs(got - want) / want)
        detail.append(f"{bpk} b/key k={k}: {got:.3%} vs {want:.3%}")
    report("measured FPR ~= (1-e^(-kn/m))^k", worst < 0.2, "; ".join(detail))
    bf2 = BloomFilter.from_bytes(bf.to_bytes())
    same = all(bf2.might_contain(k) == bf.might_contain(k) for k in keys[:500] + [b"x%d" % i
                                                                                 for i in range(500)])
    report("serialize / deserialize round-trip", same, f"{len(bf.to_bytes()):,} bytes for 3,000 keys")


# --------------------------------------------------------------------------- 2
def check_logkv():
    print("\n2. Bitcask-style log + hash index (log_kv.py)")
    disk = SimDisk()
    db = LogKV(disk, max_file_bytes=4096, merge_ratio=0.6)
    model, bad = {}, 0
    for kind, k, v in random_ops(6000, 500, seed=1, scans=False):
        if kind == "put":
            db.put(k, v)
        elif kind == "del":
            db.delete(k)
        elif db.get(k) != model.get(k):
            bad += 1
        apply(model, (kind, k, v))
    report("LogKV == dict over 6,000 ops with auto-merge", bad == 0 and db.merges > 0,
           f"{bad} mismatches, {db.merges} merges, {len(db.data_files())} files")
    db2 = LogKV(disk)
    same = {k.decode(): db2.get(k.decode()) for k in db2.keydir} == model
    report("restart rebuilds the keydir (hint files + log scan)", same,
           f"{db2.recovery['keys']} keys from {db2.recovery['files']} files")
    rng = random.Random(2)
    fails, torn_seen, trials = 0, 0, 40
    for t in range(trials):
        disk = SimDisk()
        db = LogKV(disk, max_file_bytes=1024, merge_ratio=0.5)
        model = {}
        disk.arm_crash(rng.randrange(20, 600), rng)
        before = after = None
        for op in random_ops(400, 60, seed=100 + t, scans=False):
            before = dict(model)
            try:
                if op[0] == "put":
                    db.put(op[1], op[2])
                elif op[0] == "del":
                    db.delete(op[1])
            except Crash:
                after = dict(model)
                apply(after, op)
                break
            apply(model, op)
        else:
            before = after = model
        disk.crash(rng)
        db = LogKV(disk)
        got = {k.decode(): db.get(k.decode()) for k in db.keydir}
        fails += got not in (before, after)
        torn_seen += db.recovery["torn_bytes"] > 0
    report("crash anywhere (incl. mid-merge), recover == last acked state", fails == 0,
           f"{trials} crashes, {fails} wrong, {torn_seen} had a torn tail cut off by CRC")


# --------------------------------------------------------------------------- 3
def run_vs_dict(db, ops) -> tuple:
    model, bad, scans = {}, 0, 0
    for kind, k, v in ops:
        if kind == "put":
            db.put(k, v)
        elif kind == "del":
            db.delete(k)
        elif kind == "get":
            bad += db.get(k) != model.get(k)
        else:
            scans += 1
            want = sorted((kk, vv) for kk, vv in model.items() if k <= kk <= v)
            bad += db.scan(k, v) != want
        apply(model, (kind, k, v))
    return model, bad, scans


def check_lsm():
    print("\n3. LSM-tree vs dict (lsm.py)")
    for policy, seed in (("leveled", 3), ("tiered", 4)):
        db = LSMTree(SimDisk(), compaction=policy, memtable_bytes=2048, block_size=256)
        model, bad, scans = run_vs_dict(db, random_ops(10000, 2000, seed))
        s = db.stats
        report(f"{policy}: == dict over 10,000 ops", bad == 0 and all_items(db) == model,
               f"{bad} mismatches, {scans} scans, {s.flushes} flushes, {s.compactions} "
               f"compactions, write amp {s.write_amp():.1f}")
        if policy == "leveled":
            overlap = any(a.max_key >= b.min_key for lvl in db.levels[1:]
                          for a, b in zip(lvl, lvl[1:]))
            sizes_ok = all(sum(t.size for t in db.levels[i]) <= db._level_limit(i)
                           for i in range(1, len(db.levels)))
            report("leveled shape: L1+ sorted & non-overlapping, L0 < trigger, sizes <= limits",
                   not overlap and sizes_ok and len(db.levels[0]) < db.l0_trigger,
                   "files per level " + str([len(lvl) for lvl in db.levels]))
        else:
            tiers = [t.tier for t in db.levels[0]]
            counts = [tiers.count(x) for x in set(tiers)]
            report("tiered shape: tiers non-decreasing newest->oldest, < T runs per tier",
                   tiers == sorted(tiers) and max(counts) < db.tier_size,
                   f"run tiers newest->oldest {tiers}")
        bottom = [t for t in (db.levels[-1] if policy == "leveled" else db.levels[0][-1:])]
        tombs = sum(1 for t in bottom for _, v in t.items(db.disk) if v is TOMB)
        report(f"{policy}: no tombstone survives in the bottom level/oldest run",
               tombs == 0 and s.tombstones_dropped > 0,
               f"{tombs} tombstones at the bottom, {s.tombstones_dropped:,} dropped by compaction")
    db = LSMTree(SimDisk(), memtable_bytes=2048, block_size=256, drop_tombstones_anywhere=True)
    model, bad, _ = run_vs_dict(db, random_ops(10000, 2000, 3))
    resurrected = sum(1 for k, v in all_items(db).items() if k not in model)
    report("negative control: dropping tombstones above the bottom resurrects deleted keys",
           resurrected > 0, f"{resurrected} deleted keys came back, {bad} wrong reads")


# --------------------------------------------------------------------------- 4
def crash_trial(rng, seed, sync="always", use_wal=True, rounds=2):
    """Run random writes, crash at a random disk op, recover, compare. Twice per disk so the
    second round also tests appending after a recovered (possibly torn) log.
    Returns (n_wrong, n_torn_recoveries, n_acked_lost)."""
    disk = SimDisk()
    model, wrong, torn, lost = {}, 0, 0, 0
    for rnd in range(rounds):
        db = LSMTree(disk, memtable_bytes=600, block_size=128, l0_trigger=3, sync=sync,
                     use_wal=use_wal)
        disk.arm_crash(rng.randrange(5, 400), rng)
        durable = dict(model)       # state guaranteed on disk
        window = []                 # ops after `durable` that may or may not survive
        crashed = False
        for op in random_ops(300, 80, seed=seed * 10 + rnd, scans=False):
            if op[0] == "get":
                continue
            try:
                if op[0] == "put":
                    db.put(op[1], op[2])
                else:
                    db.delete(op[1])
            except Crash as e:
                site = next((w for t, w in (("wal-", "WAL"), ("sst-", "SSTable"),
                                            ("MANIFEST", "manifest"), ("sync_dir", "dir"))
                             if t in str(e)), "other")
                CRASH_SITES[site] = CRASH_SITES.get(site, 0) + 1
                window.append(op)
                crashed = True
                break
            window.append(op)
            apply(model, op)
            if db.unsynced == 0 and (use_wal and db.sync_every or not db.mem_keys):
                durable, window = dict(model), []
        disk.crash(rng)
        db = LSMTree(disk, memtable_bytes=600, block_size=128, l0_trigger=3, sync=sync,
                     use_wal=use_wal)
        torn += db.recovery["torn_bytes"] > 0
        got = all_items(db)
        acceptable, state = [dict(durable)], dict(durable)
        for op in window:
            apply(state, op)
            acceptable.append(dict(state))
        promised = acceptable[-2:] if crashed else acceptable[-1:]  # acked (+ in-flight op)
        acked = promised[0]
        ok = got in promised if sync == "always" else got in acceptable
        if sync == "never" or not use_wal:
            ok = got in promised  # the promise an ack makes: everything acked survives
        if not ok:
            wrong += 1
            lost += sum(1 for k, v in acked.items() if got.get(k) != v)
        model = got
    return wrong, torn, lost


def check_crash():
    print("\n4. Crash recovery (crash at a random disk operation, SimDisk power-cut model)")
    rng = random.Random(5)
    trials = 60
    tot = [0, 0, 0]
    for t in range(trials):
        for i, x in enumerate(crash_trial(rng, t)):
            tot[i] += x
    sites = ", ".join(f"{n} in {w}" for w, n in sorted(CRASH_SITES.items(), key=lambda x: -x[1]))
    report("fsync every write: recover == all acked writes (+ maybe the one in flight)",
           tot[0] == 0, f"{2 * trials} crashes: {sites}; {tot[0]} wrong")
    report("torn WAL tails detected by CRC and discarded", tot[1] > 0,
           f"{tot[1]} of {2 * trials} recoveries cut a torn/garbage tail")
    wrong = 0
    for t in range(trials):
        wrong += crash_trial(rng, 500 + t, sync="every:8")[0]
    report("periodic fsync every 8 writes: recover == some prefix >= last fsync", wrong == 0,
           f"{2 * trials} crashes, {wrong} wrong")
    lost_trials, lost_keys = 0, 0
    for t in range(30):
        w, _, lk = crash_trial(rng, 900 + t, sync="never")
        lost_trials += w
        lost_keys += lk
    report("negative control: WAL without fsync loses acknowledged writes", lost_trials > 0,
           f"{lost_trials} of 60 crashes lost acked data ({lost_keys} keys)")
    lost_trials = 0
    for t in range(30):
        lost_trials += crash_trial(rng, 1300 + t, use_wal=False)[0]
    report("negative control: no WAL at all loses the whole memtable", lost_trials > 0,
           f"{lost_trials} of 60 crashes lost acked data")


# --------------------------------------------------------------------------- 5
class NoRebalanceTree(BPlusTree):
    """Deliberately broken: never borrows or merges after a delete."""

    def _rebalance(self, parent, i):
        return


def check_btree():
    print("\n5. B+tree (btree.py)")
    for order, n_ops, seed in ((3, 4000, 6), (4, 4000, 7), (5, 4000, 8), (32, 8000, 9)):
        t = BPlusTree(order=order)
        rng = random.Random(seed)
        model, bad, violations = {}, 0, []
        for i in range(n_ops):
            k = rng.randrange(3000)
            r = rng.random()
            if r < 0.5:
                t.put(k, i)
                model[k] = i
            elif r < 0.8:
                bad += t.delete(k) != (k in model)
                model.pop(k, None)
            elif r < 0.95:
                bad += t.get(k) != model.get(k)
            else:
                hi = k + rng.randrange(1, 200)
                bad += t.range(k, hi) != sorted((a, b) for a, b in model.items() if k <= a <= hi)
            if i % 400 == 0:
                violations += t.check_invariants()
        violations += t.check_invariants()
        report(f"order {order}: == dict over {n_ops:,} ops, invariants every 400 ops",
               bad == 0 and not violations and t.size == len(model),
               f"{bad} mismatches, {len(violations)} violations, height {t.height()}, "
               f"{t.splits} splits, {t.merges} merges")
    rng = random.Random(10)
    keys = rng.sample(range(10 ** 9), 60000)
    t = BPlusTree(order=64)
    for k in keys:
        t.put(k, k)
    s = t.stats()
    report("random inserts leave leaves ~ln 2 = 69.3% full (Yao 1978)",
           abs(s["leaf_fill"] - math.log(2)) < 0.03, f"measured {s['leaf_fill']:.1%}")
    hmax = 1 + math.ceil(math.log(len(keys) / t.min_keys, t.min_keys + 1))
    hmin = height_formula(len(keys), t.order, t.max_keys)
    report("height within [full-tree, half-full-tree] bounds", hmin <= s["height"] <= hmax,
           f"{len(keys):,} keys, order 64: {hmin} <= {s['height']} <= {hmax}")
    b = BPlusTree.bulk_load(sorted((k, k) for k in keys), order=64)
    sb = b.stats()
    ok = not b.check_invariants() and all(b.get(k) == k for k in keys[:3000])
    report("bulk load: valid tree, 100% leaves, fewer pages", ok and sb["pages"] < s["pages"],
           f"{sb['pages']:,} vs {s['pages']:,} pages, height {sb['height']} vs {s['height']}")
    nb = NoRebalanceTree(order=5)
    for k in range(400):
        nb.put(k, k)
    for k in range(0, 400, 3):
        nb.delete(k)
    for k in range(1, 400, 3):
        nb.delete(k)
    errs = nb.check_invariants()
    report("negative control: no rebalance on delete -> invariant checker flags underfull pages",
           any("underfull" in e for e in errs), f"{len(errs)} violations, e.g. {errs[0] if errs else '-'}")


# --------------------------------------------------------------------------- 6
def check_columnar():
    print("\n6. Column store and encodings (columnar.py)")
    rng = random.Random(11)
    ok = True
    for _ in range(200):
        vals = [rng.choice("aab") for _ in range(rng.randrange(0, 50))]
        ok &= rle_decode(rle_encode(vals)) == vals
        d, codes = dict_encode(vals)
        ok &= [d[c] for c in codes] == vals
        bits = rng.randrange(1, 13)
        ints = [rng.randrange(1 << bits) for _ in range(rng.randrange(0, 60))]
        ok &= bitunpack(bitpack(ints, bits), bits, len(ints)) == ints
        seq = [rng.randrange(-10 ** 6, 10 ** 12) for _ in range(rng.randrange(0, 40))]
        ok &= delta_varint_decode(delta_varint_encode(seq)) == seq
    report("RLE, dictionary, bit-packing, delta+zigzag varint round-trip", ok, "200 random cases each")
    rows = make_events(30000, seed=3)
    rs, cs = RowStore(rows), ColumnStore(rows)
    good = True
    for c in ("US", "IN", "PL"):
        a, br = rs.sum_where_country(c)
        b, bc = cs.sum_where_country(c)
        good &= a == b
    report("column query == row query; bytes scanned", good,
           f"row {br:,} B vs column {bc:,} B ({br / bc:.1f}x less)")


# --------------------------------------------------------------------------- 7
def check_real_files():
    print("\n7. Real files (RealDisk under storage_engines/out/)")
    root = os.path.join(HERE, "out", "check_lsm")
    shutil.rmtree(root, ignore_errors=True)
    db = LSMTree(RealDisk(root), memtable_bytes=2048, sync="every:50")
    model, bad, _ = run_vs_dict(db, random_ops(1500, 300, 12, scans=False))
    db.disk.close()
    db = LSMTree(RealDisk(root), memtable_bytes=2048)
    same = all_items(db) == model
    files = len(db.disk.list())
    db.disk.close()
    shutil.rmtree(root, ignore_errors=True)
    report("LSM on real files: close, reopen, == dict", same and bad == 0,
           f"{len(model)} keys, {files} files on disk at reopen")


# --------------------------------------------------------------------------- 8
def expected_versions(history: list, snaps: list) -> int:
    """Brute force: versions a full compaction must keep = per key, the distinct versions that
    some open snapshot or the latest read sees, minus tombstones with nothing older kept."""
    by_key = {}
    for k, seq, v in history:
        by_key.setdefault(k, []).append((seq, v))
    total = 0
    for vers in by_key.values():
        seen = []
        for r in sorted(snaps) + [float("inf")]:
            vis = max((sv for sv in vers if sv[0] <= r), default=None)
            if vis is not None and (not seen or seen[-1] != vis):
                seen.append(vis)
        while seen and seen[0][1] is None:      # leading (oldest) tombstones are dropped
            seen.pop(0)
        total += len(seen)
    return total


def snapshot_run(seed: int, ignore: bool = False) -> tuple:
    rng = random.Random(seed)
    db = SnapshotLSM(memtable_limit=16, ignore_snapshots=ignore)
    model, history, snaps, bad, reads = {}, [], {}, 0, 0
    for _ in range(3000):
        r = rng.random()
        k = "k%03d" % rng.randrange(60)
        if r < 0.55:
            v = "v%d" % rng.randrange(10 ** 6)
            history.append((k, db.put(k, v), v))
            model[k] = v
        elif r < 0.70:
            history.append((k, db.delete(k), None))
            model.pop(k, None)
        elif r < 0.73:
            snaps[db.snapshot()] = dict(model)
        elif r < 0.77 and snaps:
            s = rng.choice(sorted(snaps))
            db.release(s)
            if s not in db.open:
                del snaps[s]
        elif r < 0.90 and len(db.runs) > 1:
            i = rng.randrange(len(db.runs) - 1)
            db.compact(i, rng.randrange(i + 1, len(db.runs)))
        elif r < 0.93:
            for s, view in snaps.items():
                for key in ("k%03d" % j for j in range(0, 60, 7)):
                    reads += 1
                    bad += db.get(key, s) != view.get(key)
    db.compact_all()
    for s, view in list(snaps.items()) + [(float("inf"), model)]:
        for key in ("k%03d" % j for j in range(60)):
            reads += 1
            bad += db.get(key, s) != view.get(key)
    return db, bad, reads, len(snaps), expected_versions(history, list(db.open))


def check_snapshots():
    print("\n8. LSM snapshots and sequence numbers (lsm_snapshots.py)")
    bad = reads = snaps = kept = want = dropped = 0
    for seed in range(4):
        db, b, r, n, e = snapshot_run(seed)
        bad, reads, snaps, kept, want = bad + b, reads + r, snaps + n, kept + db.versions(), want + e
        dropped += db.dropped
    report("reads at every open snapshot == a dict copied when it was taken",
           bad == 0, f"{reads:,} snapshot reads through random flushes and partial compactions, "
                     f"{snaps} snapshots open at the end, {bad} wrong")
    report("full compaction keeps exactly the versions some snapshot (or the latest) can see",
           kept == want and dropped > 0,
           f"{kept:,} versions kept vs {want:,} by brute force; {dropped:,} dropped")
    bad = sum(snapshot_run(seed, ignore=True)[1] for seed in range(4))
    report("negative control: compaction that ignores snapshots breaks snapshot reads",
           bad > 0, f"{bad:,} wrong snapshot reads")


def main():
    t0 = time.time()
    check_bloom()
    check_logkv()
    check_lsm()
    check_crash()
    check_btree()
    check_columnar()
    check_real_files()
    check_snapshots()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Storage engines check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
