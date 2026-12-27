/// Step-by-step terminal walkthrough of an LSM-tree at work, using the real LSMTree from lsm.hpp on
/// an in-memory SimDisk: puts flow WAL -> memtable -> flush -> L0 SSTables -> compaction into L1
/// (newest version wins, tombstones dropped at the bottom); then gets walk memtable -> L0 -> L1 with
/// bloom-filter checks; finally a power cut tears the WAL tail and recovery replays the rest.
///
/// Key idea: watch where every byte goes. A put touches the disk exactly once (a sequential WAL
/// append + fsync); everything else (flush, compaction) is background work that rewrites data in big
/// sequential chunks. A get pays for that by looking in several places, and bloom filters make most
/// of those looks free.
///
///     ./run storage_engines/lsm_visual              (press Enter between steps)
///     ./run storage_engines/lsm_visual --no-pause
#include "storage_engines/lsm.hpp"

#include "common/args.hpp"
#include "common/term.hpp"

using namespace storage_engines;

void wait_for_enter() { lab::pause("  [Enter] "); }

void step(const std::string& title) {
    const std::string line = repeat("=", 78);
    print("\n{}\n  {}\n{}", line, title, line);
}

/// The memtable as a box, the WAL as one line, and every level with its files.
void draw(LSMTree& db) {
    const std::string wal = db.disk.exists(db.wal_name) ? db.disk.read_all(db.wal_name) : "";
    std::vector<std::string> pairs;
    for (const auto& [key, value] : db.mem) pairs.push_back(key + "=" + value.value_or("<tomb>"));
    const std::string content = pairs.empty() ? "(empty)" : join(pairs, "  ");
    const std::size_t width = std::max<std::size_t>(40, content.size() + 2);
    const std::string label = f(" memtable ({} of {} B) ", db.mem_size, db.opt.memtable_bytes);
    print("  RAM   ┌{}{}┐", label, repeat("─", width - label.size()));
    print("        │ {} │", ljust(content, width - 2));
    print("        └{}┘", repeat("─", width));
    print("  DISK  {}: {} records, {} B (append-only, fsynced)", db.wal_name, decode_wal(wal).records.size(),
          wal.size());
    for (std::size_t level = 0; level < db.levels.size(); ++level) {
        std::vector<std::string> files;
        for (const SSTable& t : db.levels[level])
            files.push_back(
                f("[{}: {}..{}, {} keys, {} blk]", t.name.substr(4, 6), t.min_key, t.max_key, t.count, t.index.size()));
        print("        L{}  {}", level, files.empty() ? "(empty)" : join(files, "  "));
    }
}

void put(LSMTree& db, const std::string& key, const Value& value) {
    const Stats before = db.stats;
    if (value == TOMB) {
        db.erase(key);
        print("\n  delete({})  -> WAL append (a tombstone record) + fsync, memtable[{}] = <tomb>", repr(key), key);
    } else {
        db.put(key, *value);
        print("\n  put({}, {})  -> WAL append + fsync, then memtable insert (sorted)", repr(key), repr(*value));
    }
    const Stats& s = db.stats;
    if (s.flushes > before.flushes) {
        print("  ** memtable full: freeze it, open a new WAL, write it out as ONE sorted file:");
        if (s.compactions == before.compactions) {
            const SSTable& t = db.levels[0][0];
            print(
                "     {}: {} data blocks + sparse index ({} first-keys) + bloom filter + footer = {} B, fsync, "
                "MANIFEST swap, delete old WAL",
                t.name, t.index.size(), t.index.size(), t.size);
        } else {
            print("     (an L0 file, merged away at once by the compaction below)");
        }
    }
    if (s.compactions > before.compactions) {
        print(
            "  ** L0 reached {} files: COMPACTION merges L0 + overlapping L1 files (k-way merge, newest version wins)",
            db.opt.l0_trigger);
        if (s.tombstones_dropped > before.tombstones_dropped)
            print("     {} tombstone(s) dropped: nothing older can exist below the output level",
                  s.tombstones_dropped - before.tombstones_dropped);
    }
    draw(db);
}

void put_all(LSMTree& db, const std::vector<std::pair<std::string, Value>>& writes) {
    for (const auto& [key, value] : writes) put(db, key, value);
    wait_for_enter();
}

int main(int argc, char** argv) {
    Args args(argc, argv, "An LSM-tree at work, step by step.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    args.done();

    SimDisk disk;
    const LSMOptions options = {
        .memtable_bytes = 90, .block_size = 48, .bloom_bits = 10, .l0_trigger = 2, .level_base_bytes = 10'000};
    LSMTree db(disk, options);
    step("1. An empty LSM-tree: one empty WAL, an empty memtable, no SSTables");
    draw(db);
    wait_for_enter();

    step("2. Writes: each one is a sequential append to the WAL, then a sorted insert in RAM");
    put_all(db, {{"fig", "purple"}, {"apple", "red"}, {"kiwi", "green"}, {"banana", "yellow"}});

    step("3. The memtable fills up: flush to an immutable SSTable in L0");
    put_all(db, {{"cherry", "red"}, {"date", "brown"}});

    step("4. Overwrites and a delete are newer records; 2nd flush -> L0 trigger -> compaction");
    put_all(db, {{"apple", "green"},
                 {"grape", "violet"},
                 {"kiwi", TOMB},
                 {"lime", "green"},
                 {"mango", "orange"},
                 {"pear", "yellow"}});
    print("\n  After compaction: one version per key in L1, and 'kiwi' (deleted) is gone for good:");
    print("  its tombstone and the old value it shadowed were both dropped (L1 is the bottom).");
    wait_for_enter();

    step("5. More writes: a new L0 file on top of L1, plus a fresh memtable");
    put_all(db, {{"apple", "pink"},
                 {"plum", "blue"},
                 {"quince", "gold"},
                 {"cherry", "dark"},
                 {"banana", "green"},
                 {"fig", "black"}});

    step("6. Reads walk newest -> oldest and stop at the first hit");
    for (const std::string key : {"fig", "apple", "grape", "date", "kiwi", "zucchini"}) {
        const LSMTree::Explained e = db.get_explained(key);
        print("\n  get({}) = {}", repr(key), e.value);
        for (const auto& [where, what] : e.steps) print("     {:<22} {}", where, what);
    }
    print("\n  'kiwi' and 'zucchini' cost zero disk reads: key ranges and bloom filters ruled out");
    print("  every file. That is why LSM point reads stay cheap despite many files.");
    wait_for_enter();

    step("7. Power cut in the middle of a WAL append (a torn write)");
    Random rng(3);
    db.put("orange", "orange");
    db.put("peach", "pink");
    print(
        "  put('orange'), put('peach') acked; WAL holds {} B. Now put('raspberry') and pull the plug while its record "
        "is being written...",
        disk.size(db.wal_name));
    disk.arm_crash(0, rng);
    try {
        db.put("raspberry", "red");
    } catch (const Crash& e) {
        print("  CRASH during: {}", e.what());
    }
    print("  WAL now holds {} B; the last record is torn (only part of it was written)", disk.size(db.wal_name));
    disk.crash(rng);
    LSMTree recovered(disk, options);
    print("  recovery: load MANIFEST, open SSTables (footer + index + bloom only), replay WAL:");
    print("    {} records replayed, {} torn bytes discarded (CRC mismatch / short record)", recovered.recovery.replayed,
          recovered.recovery.torn_bytes);
    print("  get('peach') = {} (acked before the crash: must survive)", recovered.get("peach"));
    print("  get('raspberry') = {} (never acked: may be lost)", recovered.get("raspberry"));
    print("  recovery then flushes what it replayed and starts a fresh WAL, so new appends never");
    print("  land after the torn tail (where the next replay would stop and drop them).");
    draw(recovered);
    const Stats& s = db.stats;
    print(
        "\n  Totals before the crash: {} B written by the app, {} B to the WAL, {} B by flushes, {} B by compaction -> "
        "write amplification {:.1f}x",
        s.user_bytes, s.wal_bytes, s.flush_bytes, s.compact_write, s.write_amp());
}
