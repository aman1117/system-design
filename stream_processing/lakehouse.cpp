/// Run the lakehouse table of lakehouse.hpp: what is on the object store, two writers racing for the
/// same version, random concurrent operations against a serial replay, pointer commits, data
/// skipping, small files and vacuum.
///
///     ./run stream_processing/lakehouse
#include "stream_processing/lakehouse.hpp"

using namespace stream_processing;

/// UPDATE day SET v = v + 1, staged but not committed.
Transaction begin_update(DeltaTable& table, const std::string& day) {
    Transaction txn = table.begin("update", 0, day, Isolation::Serializable);
    const std::vector<std::string> paths = txn.files_in(day);
    stage_update(txn, paths, read_rows(table.store, paths));
    return txn;
}
std::vector<i64> values(DeltaTable& table, const std::string& day, std::optional<i64> version = {}) {
    std::vector<i64> v;
    for (const Row& r : table_rows(table, version))
        if (r.day == day) v.push_back(r.v);
    return v;
}

int main() {
    print("1. A Delta-style table on an object store: the log is the table");
    DeltaTable t;
    for (const std::vector<Row>& rows :
         std::vector<std::vector<Row>>{{{"d0", 1, 5, 7, 0}, {"d0", 2, 900, 3, 0}}, {{"d1", 3, 40, 40, 0}}}) {
        Transaction txn = t.begin("WRITE", 0, rows[0].day);
        txn.write_file(rows);
        txn.commit().finish();
    }
    print("   objects: {}", t.store.list(""));
    print("   log record 1 (one JSON action per line):");
    for (const std::string& line : split_lines(t.store.text(t.log_key(1)))) print("     {}", line);

    print("\n2. Two writers race to update partition d0 (UPDATE ... SET v = v + 1)");
    Transaction a = begin_update(t, "d0"), b = begin_update(t, "d0");
    a.commit().finish();
    b.commit().finish();
    print("   writer A: read version {}, attempts {}, status {}", a.snap.version, a.attempts, a.status);
    print("   writer B: read version {}, attempts {}, status {}", b.snap.version, b.attempts, b.status);
    Transaction again = begin_update(t, "d0");
    again.commit().finish();
    print("   B re-executed on version {}: {} as version {}", again.snap.version, again.status, again.version);
    print("   time travel: v at version 2 = {}, latest = {}", values(t, "d0", 2), values(t, "d0"));

    print("\n3. Concurrency: 6 writers x 6 ops (append/update/overwrite/compact), 2 partitions");
    for (const Isolation level : {Isolation::Serializable, Isolation::WriteSerializable}) {
        ConcurrentRun run = run_concurrent({.seed = 3, .isolation = level});
        const std::vector<Op> order =
            level == Isolation::Serializable ? log_order(run) : write_serializable_order(run).ops;
        print("   {:18s}: {} commits, {} log writes, conflicts {}, == serial replay: {}", name(level),
              run.stats.committed, run.stats.log_writes, run.stats.conflicts,
              table_rows(run.table) == replay_ops(order));
    }

    print("\n4. Pointer commits: compare-and-swap vs plain PUT (last writer wins)");
    for (const bool cas : {true, false}) {
        const PointerRace r = pointer_race(cas);
        print("   {}: {}/{} appends survive, {} CAS retries", cas ? "CAS" : "PUT", r.survive, r.expected, r.retries);
    }

    print("\n5. Data skipping: share of files read by a 32-wide range predicate (200 files)");
    for (const auto& [layout, share] : skipping_table())
        print("   layout {:7s}: x-predicate {:6.1%}   y-predicate {:6.1%}", name(layout), share.x, share.y);

    print("\n6. Small files: files a full scan opens after 60 streaming commits of 8 files");
    print("   never compacted: {}; OPTIMIZE every 10 commits: {}", small_files().back(), small_files(10).back());

    print("\n7. Vacuum: deletes unreferenced files older than the retention threshold");
    DeltaTable hourly = hourly_updates(200);
    print(
        "   200 hourly UPDATEs, VACUUM at hour 200 with 168 h retention: {} files deleted, versions 32-200 still "
        "readable",
        vacuum(hourly));
    for (const double hours : {168.0, 1.0}) {
        const VacuumRace r = vacuum_during_write(hours);
        print("   retention {:5.0f} h, VACUUM 2 h into a 3 h write: commit {}, table readable afterwards: {}", hours,
              r.status, r.readable);
    }
}
