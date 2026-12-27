/// What one open snapshot costs, what three readers at different snapshots see, and what goes wrong
/// when compaction ignores snapshots.
///
///     ./run storage_engines/lsm_snapshots
#include "storage_engines/lsm_snapshots.hpp"

#include <optional>

using namespace storage_engines;

int main() {
    const int n_keys = 1000, rounds = 20;
    const auto name = [](int k) { return f("k{:04d}", k); };
    for (const bool hold : {false, true}) {
        SnapshotLSM db(256);
        for (int k = 0; k < n_keys; ++k) db.put(name(k), "v0");
        std::optional<u64> snap;
        if (hold) snap = db.snapshot();
        for (int r = 1; r <= rounds; ++r) {
            for (int k = 0; k < n_keys; ++k) db.put(name(k), f("v{}", r));
            if (r % 5 == 0) db.compact_all();
        }
        db.compact_all();
        const Value old = snap ? db.get("k0042", *snap) : Value("-");
        print(
            "{:18}: {:,} writes of {:,} keys -> {:,} versions after full compaction ({:,} dropped); read k0042 "
            "latest={} at snapshot={}",
            hold ? "one snapshot held" : "no snapshot", rounds * n_keys + n_keys, n_keys, db.versions(), db.dropped,
            db.get("k0042"), old);
    }

    SnapshotLSM db(8);
    db.put("a", "1");
    const u64 s1 = db.snapshot();
    db.erase("a");
    const u64 s2 = db.snapshot();
    db.put("a", "3");
    db.compact_all();
    print(
        "\nput a=1, snapshot s1, delete a, snapshot s2, put a=3, compact: s1 sees {}, s2 sees {}, latest {}; {} "
        "versions kept (the tombstone stays: s2 needs it)",
        db.get("a", s1), db.get("a", s2), db.get("a"), db.versions());

    SnapshotLSM bad(8, /*ignore_snapshots=*/true);
    bad.put("a", "1");
    const u64 s = bad.snapshot();
    bad.put("a", "2");
    bad.compact_all();
    print("ignore_snapshots: snapshot taken when a=1 now reads {}", bad.get("a", s));
}
