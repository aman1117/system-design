"""
One workload, five engines, three costs: the RUM conjecture measured.

Key idea (Athanassoulis et al., EDBT 2016): an access method can optimise at most two of
Read cost, Update cost and Memory/space overhead; making one cheaper makes another dearer. We
run the same workload on every engine in this folder and measure

    write amplification   bytes written to the device / bytes the application wrote
    read I/Os per get     data-block/page reads for a point lookup, with each engine's
                          in-RAM structures (keydir; index+bloom; internal B-tree pages) warm
    range-scan I/Os       reads for a scan of 20 consecutive keys
    space amplification   bytes on disk / bytes of live key+value data

Workload: load N keys in random order, then 2N uniform random overwrites (values 40 B).

Run:
    python storage_engines/compare.py
"""
from __future__ import annotations

import random

from btree import BPlusTree
from disk import SimDisk
from log_kv import LogKV
from lsm import LSMTree, encode_wal_record

VALUE_LEN = 40


def workload(n_keys: int, seed: int):
    rng = random.Random(seed)
    keys = ["key%08d" % (i * 7919 % 10 ** 8) for i in range(n_keys)]
    load = keys[:]
    rng.shuffle(load)
    ops = [(k, "v0-" + k) for k in load]
    for i in range(2 * n_keys):
        k = keys[rng.randrange(n_keys)]
        ops.append((k, ("v%d-" % (i + 1)).ljust(VALUE_LEN, "x")))
    return keys, ops


def missing_key(i: int) -> str:
    return "key%08d" % ((i + 1) * 7919 % 10 ** 8 + 1)


def _final(ops) -> dict:
    model = {}
    for k, v in ops:
        model[k] = v
    return model


def measure_lsm(policy: str, keys, ops, model, bloom_bits=10, memtable=4096, rng_seed=1):
    db = LSMTree(SimDisk(), compaction=policy, memtable_bytes=memtable, bloom_bits=bloom_bits)
    for k, v in ops:
        db.put(k, v)
    live = sum(len(k) + len(v) for k, v in model.items())
    s, rng = db.stats, random.Random(rng_seed)
    s.gets = s.blocks_read = s.files_probed = 0
    for _ in range(1000):
        k = keys[rng.randrange(len(keys))]
        assert db.get(k) == model[k]
    hit_io = s.blocks_read / s.gets
    s.gets = s.blocks_read = 0
    for i in range(1000):  # absent keys INSIDE the key range, so blooms are really consulted
        assert db.get(missing_key(i)) is None
    miss_io = s.blocks_read / s.gets
    sorted_keys = sorted(keys)
    r0 = db.disk.c.reads
    for _ in range(100):
        i = rng.randrange(len(keys) - 20)
        db.scan(sorted_keys[i], sorted_keys[i + 19])
    return {"write_amp": s.write_amp(), "get_io": hit_io, "miss_io": miss_io,
            "scan_io": (db.disk.c.reads - r0) / 100, "space_amp": db.disk_bytes() / live,
            "ram_bytes_per_key": bloom_bits / 8 + 16 * len(db.levels) / 64,
            "files": sum(len(lvl) for lvl in db.levels)}


def measure_logkv(keys, ops, model, rng_seed=1):
    disk = SimDisk()
    db = LogKV(disk, max_file_bytes=64 * 1024, sync=False, merge_ratio=0.5)
    for k, v in ops:
        db.put(k, v)
    live = sum(len(k) + len(v) for k, v in model.items())
    rng = random.Random(rng_seed)
    r0 = disk.c.reads
    for _ in range(1000):
        k = keys[rng.randrange(len(keys))]
        assert db.get(k) == model[k]
    get_io = (disk.c.reads - r0) / 1000
    return {"write_amp": disk.c.bytes_written / db.user_bytes, "get_io": get_io, "miss_io": 0.0,
            "scan_io": float(len(db.data_files())),  # no order: a range scan reads everything
            "space_amp": db.disk_bytes() / live,
            "ram_bytes_per_key": 11 + 28, "files": len(db.data_files()), "merges": db.merges}


def measure_btree(keys, ops, model, cow: bool, checkpoint_every: int = 1000, txn: int = 1,
                  rng_seed=1):
    t = BPlusTree(order=64, page_bytes=4096, pin_internal=True)
    wal = 0
    page_writes = 0
    for i, (k, v) in enumerate(ops):
        t.put(k, v)
        if cow and txn > 1 and (i + 1) % txn == 0:
            page_writes += t.cow_commit()
        if not cow:
            wal += len(encode_wal_record(1, k.encode(), v.encode()))
            if (i + 1) % checkpoint_every == 0:
                page_writes += t.checkpoint() if not cow else t.cow_commit()
    page_writes += t.checkpoint() if not cow else t.cow_commit()
    user = sum(len(k) + len(v) for k, v in ops)
    if cow:
        written = (t.pages_written_cow if txn == 1 else page_writes) * t.page_bytes
    else:
        written = page_writes * t.page_bytes + wal
    live = sum(len(k) + len(v) for k, v in model.items())
    rng = random.Random(rng_seed)
    t.page_reads = 0
    for _ in range(1000):
        k = keys[rng.randrange(len(keys))]
        assert t.get(k) == model[k]
    get_io = t.page_reads / 1000
    sorted_keys = sorted(keys)
    t.page_reads = 0
    for _ in range(100):
        i = rng.randrange(len(keys) - 20)
        t.range(sorted_keys[i], sorted_keys[i + 19])
    st = t.stats()
    return {"write_amp": written / user, "get_io": get_io, "miss_io": get_io,
            "scan_io": t.page_reads / 100, "space_amp": st["pages"] * t.page_bytes / live,
            "ram_bytes_per_key": st["internal"] * t.page_bytes / len(keys),
            "files": st["pages"], "height": st["height"], "leaf_fill": st["leaf_fill"]}


def run_all(n_keys: int = 20000, seed: int = 0) -> dict:
    keys, ops = workload(n_keys, seed)
    model = _final(ops)
    return {
        "Bitcask log": measure_logkv(keys, ops, model),
        "LSM leveled": measure_lsm("leveled", keys, ops, model),
        "LSM tiered": measure_lsm("tiered", keys, ops, model),
        "B+tree in-place": measure_btree(keys, ops, model, cow=False),
        "B+tree CoW": measure_btree(keys, ops, model, cow=True),
        "B+tree CoW txn1k": measure_btree(keys, ops, model, cow=True, txn=1000),
    }


def main() -> None:
    n = 20000
    print(f"Load {n:,} keys, then {2 * n:,} random overwrites (11 B keys, ~40 B values)\n")
    res = run_all(n)
    print(f"{'engine':<16} {'write amp':>9} {'I/O per get':>11} {'I/O per miss':>12} "
          f"{'I/O per scan20':>14} {'space amp':>9}")
    for name, r in res.items():
        print(f"{name:<16} {r['write_amp']:>9.2f} {r['get_io']:>11.2f} {r['miss_io']:>12.2f} "
              f"{r['scan_io']:>14.2f} {r['space_amp']:>9.2f}")
    print("\nB+tree in-place: 4 KB pages written back every 1,000 ops + a redo-log record per op;"
          "\nB+tree CoW: every update (one transaction) writes a new copy of each page on the"
          "\n  root-to-leaf path; CoW txn1k: 1,000 updates per transaction share the copied pages."
          "\nBitcask: a range scan has no order to use, so it reads every data file.")


if __name__ == "__main__":
    main()
