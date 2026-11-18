"""
Step-by-step terminal walkthrough of an LSM-tree at work, using the real LSMTree from lsm.py on
an in-memory SimDisk: puts flow WAL -> memtable -> flush -> L0 SSTables -> compaction into L1
(newest version wins, tombstones dropped at the bottom); then gets walk memtable -> L0 -> L1
with bloom-filter checks; finally a power cut tears the WAL tail and recovery replays the rest.

Key idea: watch where every byte goes. A put touches the disk exactly once (a sequential WAL
append + fsync); everything else (flush, compaction) is background work that rewrites data in
big sequential chunks. A get pays for that by looking in several places, and bloom filters make
most of those looks free.

Run:
    python storage_engines/lsm_visual.py              (press Enter between steps)
    python storage_engines/lsm_visual.py --no-pause
"""
from __future__ import annotations

import random
import sys

from disk import Crash, SimDisk
from lsm import LSMTree, TOMB, decode_wal

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def step(title: str) -> None:
    print("\n" + "=" * 78)
    print(f"  {title}")
    print("=" * 78)


def fmt(v) -> str:
    return "<tomb>" if v is TOMB else v


def draw(db: LSMTree) -> None:
    wal = db.disk.read_all(db.wal_name) if db.disk.exists(db.wal_name) else b""
    recs, _ = decode_wal(wal)
    mem = "  ".join(f"{k}={fmt(db.mem[k])}" for k in db.mem_keys) or "(empty)"
    width = max(40, len(mem) + 2)
    label = f" memtable ({db.mem_size} of {db.memtable_bytes} B) "
    print("  RAM   ┌" + label + "─" * (width - len(label)) + "┐")
    print(f"        │ {mem.ljust(width - 2)} │")
    print("        └" + "─" * width + "┘")
    print(f"  DISK  {db.wal_name}: {len(recs)} records, {len(wal)} B (append-only, fsynced)")
    for lvl, files in enumerate(db.levels):
        boxes = "  ".join(f"[{t.name[4:10]}: {t.min_key}..{t.max_key}, {t.count} keys, "
                          f"{len(t.offsets)} blk]" for t in files) or "(empty)"
        print(f"        L{lvl}  {boxes}")


def put(db: LSMTree, k: str, v) -> None:
    before = (db.stats.flushes, db.stats.compactions, db.stats.tombstones_dropped)
    if v is TOMB:
        db.delete(k)
        print(f"\n  delete({k!r})  -> WAL append (a tombstone record) + fsync, memtable[{k}] = <tomb>")
    else:
        db.put(k, v)
        print(f"\n  put({k!r}, {v!r})  -> WAL append + fsync, then memtable insert (bisect)")
    if db.stats.flushes > before[0]:
        t = db.levels[0][0] if db.stats.compactions == before[1] else None
        print("  ** memtable full: freeze it, open a new WAL, write it out as ONE sorted file:")
        if t is not None:
            print(f"     {t.name}: {len(t.offsets)} data blocks + sparse index ({len(t.first_keys)}"
                  f" first-keys) + bloom filter + footer = {t.size} B, fsync, MANIFEST swap,"
                  " delete old WAL")
        else:
            print("     (an L0 file, merged away at once by the compaction below)")
    if db.stats.compactions > before[1]:
        print(f"  ** L0 reached {db.l0_trigger} files: COMPACTION merges L0 + overlapping L1 files"
              " (k-way merge, newest version wins)")
        if db.stats.tombstones_dropped > before[2]:
            print(f"     {db.stats.tombstones_dropped - before[2]} tombstone(s) dropped: "
                  "nothing older can exist below the output level")
    draw(db)


def main() -> None:
    disk = SimDisk()
    db = LSMTree(disk, memtable_bytes=90, block_size=48, l0_trigger=2, bloom_bits=10,
                 level_base_bytes=10_000)
    step("1. An empty LSM-tree: one empty WAL, an empty memtable, no SSTables")
    draw(db)
    pause()

    step("2. Writes: each one is a sequential append to the WAL, then a sorted insert in RAM")
    for k, v in (("fig", "purple"), ("apple", "red"), ("kiwi", "green"), ("banana", "yellow")):
        put(db, k, v)
    pause()

    step("3. The memtable fills up: flush to an immutable SSTable in L0")
    for k, v in (("cherry", "red"), ("date", "brown")):
        put(db, k, v)
    pause()

    step("4. Overwrites and a delete are newer records; 2nd flush -> L0 trigger -> compaction")
    for k, v in (("apple", "green"), ("grape", "violet"), ("kiwi", TOMB), ("lime", "green"),
                 ("mango", "orange"), ("pear", "yellow")):
        put(db, k, v)
    pause()

    print("\n  After compaction: one version per key in L1, and 'kiwi' (deleted) is gone for good:"
          "\n  its tombstone and the old value it shadowed were both dropped (L1 is the bottom).")
    pause()

    step("5. More writes: a new L0 file on top of L1, plus a fresh memtable")
    for k, v in (("apple", "pink"), ("plum", "blue"), ("quince", "gold"), ("cherry", "dark"),
                 ("banana", "green"), ("fig", "black")):
        put(db, k, v)
    pause()

    step("6. Reads walk newest -> oldest and stop at the first hit")
    for key in ("fig", "apple", "grape", "date", "kiwi", "zucchini"):
        value, steps = db.get_explained(key)
        print(f"\n  get({key!r}) = {value!r}")
        for where, what in steps:
            print(f"     {where:<22} {what}")
    print("\n  'kiwi' and 'zucchini' cost zero disk reads: key ranges and bloom filters ruled out"
          "\n  every file. That is why LSM point reads stay cheap despite many files.")
    pause()

    step("7. Power cut in the middle of a WAL append (a torn write)")
    rng = random.Random(3)
    db.put("orange", "orange")
    db.put("peach", "pink")
    print(f"  put('orange'), put('peach') acked; WAL holds {disk.size(db.wal_name)} B. Now"
          " put('raspberry') and pull the plug while its record is being written...")
    disk.arm_crash(0, rng)
    try:
        db.put("raspberry", "red")
    except Crash as e:
        print(f"  CRASH during: {e}")
    wal = disk.read_all(db.wal_name)
    print(f"  WAL now holds {len(wal)} B; the last record is torn (only part of it was written)")
    disk.crash(rng)
    db2 = LSMTree(disk, memtable_bytes=90, block_size=48, l0_trigger=2, level_base_bytes=10_000)
    print(f"  recovery: load MANIFEST, open SSTables (footer + index + bloom only), replay WAL:"
          f"\n    {db2.recovery['replayed']} records replayed, {db2.recovery['torn_bytes']} torn"
          " bytes discarded (CRC mismatch / short record)")
    print(f"  get('peach') = {db2.get('peach')!r} (acked before the crash: must survive)")
    print(f"  get('raspberry') = {db2.get('raspberry')!r} (never acked: may be lost)")
    print("  recovery then flushes what it replayed and starts a fresh WAL, so new appends never"
          "\n  land after the torn tail (where the next replay would stop and drop them).")
    draw(db2)
    s = db.stats
    print(f"\n  Totals before the crash: {s.user_bytes} B written by the app, "
          f"{s.wal_bytes} B to the WAL, {s.flush_bytes} B by flushes, {s.compact_write} B by "
          f"compaction -> write amplification {s.write_amp():.1f}x")


if __name__ == "__main__":
    main()
